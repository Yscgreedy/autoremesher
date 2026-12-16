#include <AutoRemesher/TextureBaker>

#include <core/param/texturebaker_geom.h>
#include <core/param/texturebaker_hitgrid.h>
#include <core/param/texturebaker_pack.h>

#include <oneapi/tbb/parallel_for.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace AutoRemesher {

namespace {

    // Optional inputs are dereferenced unconditionally; these stand in for the
    // ones a caller left out.
    const std::vector<Vector3> kNoVectors;
    const std::vector<std::vector<size_t>> kNoFaces;
    const std::vector<std::vector<Vector2>> kNoCornerUvs;
    const std::vector<int> kNoIds;
    const BakeImage kNoImage;

    // Bilinear tap in the colour space the channel belongs to.  `srgb` is what
    // separates a base-color bake from a data bake: an sRGB texture is decoded to
    // light before the four taps are mixed and encoded back afterwards, so a
    // 0/255 checkerboard bakes to the physical mid grey (188) instead of the
    // byte-space average (128).  Alpha is coverage, not a colour, so it is always
    // mixed as a plain byte in both modes.
    void sampleBilinear(const BakeImage& image, double u, double v, bool srgb, uint8_t* rgba)
    {
        if (!image.valid()) {
            rgba[0] = rgba[1] = rgba[2] = 255;
            rgba[3] = 255;
            return;
        }
        const auto addressUv = [](double coordinate, BakeAddressMode mode) {
            if (!std::isfinite(coordinate))
                return 0.0;
            if (BakeAddressMode::Repeat == mode)
                return coordinate - std::floor(coordinate);
            if (BakeAddressMode::MirroredRepeat == mode) {
                const double period = coordinate - 2.0 * std::floor(coordinate * 0.5);
                return period <= 1.0 ? period : 2.0 - period;
            }
            return std::clamp(coordinate, 0.0, 1.0);
        };
        const double x = addressUv(u, image.wrapU) * image.width - 0.5;
        const double y = addressUv(v, image.wrapV) * image.height - 0.5;
        const int x0 = static_cast<int>(std::floor(x));
        const int y0 = static_cast<int>(std::floor(y));
        const double fx = x - x0;
        const double fy = y - y0;
        const auto tap = [](int index, int extent, BakeAddressMode mode) {
            // For mirrored-repeat the reflected side has the same edge pixel.
            // Plain repeat, in contrast, blends the last and first at the seam.
            if (BakeAddressMode::Repeat == mode) {
                const int wrapped = index % extent;
                return wrapped < 0 ? wrapped + extent : wrapped;
            }
            return std::clamp(index, 0, extent - 1);
        };
        const auto texel = [&image, srgb, &tap](int tx, int ty, int channel) -> double {
            tx = tap(tx, static_cast<int>(image.width), image.wrapU);
            ty = tap(ty, static_cast<int>(image.height), image.wrapV);
            const uint8_t code = image.pixels[(static_cast<size_t>(ty) * image.width + tx) * 4 + channel];
            if (srgb && channel < 3)
                return static_cast<double>(srgbDecode(code));
            return static_cast<double>(code);
        };
        for (int channel = 0; channel < 4; ++channel) {
            const double top = texel(x0, y0, channel) * (1.0 - fx) + texel(x0 + 1, y0, channel) * fx;
            const double bottom = texel(x0, y0 + 1, channel) * (1.0 - fx) + texel(x0 + 1, y0 + 1, channel) * fx;
            const double blended = top * (1.0 - fy) + bottom * fy;
            if (srgb && channel < 3) {
                rgba[channel] = srgbEncode(blended);
            } else {
                rgba[channel] = static_cast<uint8_t>(std::clamp(blended, 0.0, 255.0));
            }
        }
    }

    // One material's shared raster + nearest-surface projection.  The per-texel
    // arrays are split so the hot lookup does not pull padding into cache, and
    // hit barycentrics stay double: narrowing them to float would change the
    // interpolated source UV and break byte-for-byte equality with the baseline.
    struct ProjectionCacheData {
        bool ready = false;
        size_t resolution = 0;
        int material = -1;
        const void* lowVertices = nullptr;
        const void* lowFaces = nullptr;
        const void* lowFaceUvs = nullptr;
        const void* lowFaceMaterials = nullptr;
        const void* lowFaceCornerNormals = nullptr;
        const void* highVertices = nullptr;
        const void* highTriangles = nullptr;
        const void* highFaceMaterials = nullptr;
        double normalCosine = 0.0;
        bool requireSameMaterial = true;
        baker_hitgrid::LowUvRaster lowRaster;
        std::vector<uint32_t> hitTriangles;
        std::vector<double> hitBary;
        std::vector<uint8_t> hitGated;
    };

    bool projectionCacheMatches(const ProjectionCacheData& data,
        const TextureBakeInput& input, const TextureBakeOptions& options)
    {
        return data.ready
            && data.resolution == options.resolution
            && data.material == input.material
            && data.lowVertices == input.lowVertices
            && data.lowFaces == input.lowFaces
            && data.lowFaceUvs == input.lowFaceUvs
            && data.lowFaceMaterials == input.lowFaceMaterials
            && data.lowFaceCornerNormals == input.lowFaceCornerNormals
            && data.highVertices == input.highVertices
            && data.highTriangles == input.highTriangles
            && data.highFaceMaterials == input.highFaceMaterials
            && data.normalCosine == options.normalCosine
            && data.requireSameMaterial == options.requireSameMaterial;
    }

    void buildProjectionCacheData(const TextureBakeInput& input,
        const TextureBakeOptions& options, ProjectionCacheData* data)
    {
        *data = ProjectionCacheData();
        data->resolution = options.resolution;
        data->material = input.material;
        data->lowVertices = input.lowVertices;
        data->lowFaces = input.lowFaces;
        data->lowFaceUvs = input.lowFaceUvs;
        data->lowFaceMaterials = input.lowFaceMaterials;
        data->lowFaceCornerNormals = input.lowFaceCornerNormals;
        data->highVertices = input.highVertices;
        data->highTriangles = input.highTriangles;
        data->highFaceMaterials = input.highFaceMaterials;
        data->normalCosine = options.normalCosine;
        data->requireSameMaterial = options.requireSameMaterial;

        data->lowRaster = baker_hitgrid::rasterizeLowUv(input, options);
        if (data->lowRaster.triangles.empty())
            return;

        const std::vector<Vector3>& lowVertices = input.lowVertices ? *input.lowVertices : kNoVectors;
        const std::vector<Vector3>& highVertices = input.highVertices ? *input.highVertices : kNoVectors;
        const std::vector<std::vector<size_t>>& highTriangles = input.highTriangles ? *input.highTriangles : kNoFaces;
        const std::vector<int>& highFaceMaterials = input.highFaceMaterials ? *input.highFaceMaterials : kNoIds;
        const int material = input.material;
        const size_t width = options.resolution;
        const size_t height = options.resolution;

        const baker_hitgrid::HighSurfaceIndex highSurface(highVertices, highTriangles, highFaceMaterials);
        if (highSurface.empty())
            return;

        data->hitTriangles.assign(width * height, 0xffffffffu);
        data->hitBary.assign(width * height * 3, 0.0);
        data->hitGated.assign(width * height, 0);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, data->lowRaster.owner.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t texel = range.begin(); texel < range.end(); ++texel) {
                    if (data->lowRaster.owner[texel] < 0)
                        continue;
                    const baker_hitgrid::LowSurfacePoint sample
                        = baker_hitgrid::evaluateLowTexel(data->lowRaster, texel, lowVertices, kNoVectors);
                    const baker_hitgrid::ProjectionHit hit = highSurface.project(
                        sample.point, sample.flatNormal, material, options);
                    if (!hit.valid())
                        continue;
                    data->hitTriangles[texel] = hit.triangle;
                    data->hitBary[texel * 3] = hit.bary[0];
                    data->hitBary[texel * 3 + 1] = hit.bary[1];
                    data->hitBary[texel * 3 + 2] = hit.bary[2];
                    data->hitGated[texel] = hit.gated ? 1 : 0;
                }
            });
        data->ready = true;
    }

}

struct BakeProjectionCache::Impl {
    ProjectionCacheData data;
};

BakeProjectionCache::BakeProjectionCache()
    : m_impl(std::make_unique<Impl>())
{
}

BakeProjectionCache::~BakeProjectionCache() = default;
BakeProjectionCache::BakeProjectionCache(BakeProjectionCache&&) noexcept = default;
BakeProjectionCache& BakeProjectionCache::operator=(BakeProjectionCache&&) noexcept = default;

bool BakeProjectionCache::valid() const
{
    return m_impl && m_impl->data.ready;
}

BakeImage TextureBaker::bake(const TextureBakeInput& input, BakeChannel channel,
    const TextureBakeOptions& options, TextureBakeStats* stats,
    const BakeProjectionCache* projectionCache)
{
    if (BakeChannel::GeometricAo == channel || BakeChannel::BentNormal == channel
        || BakeChannel::Curvature == channel || BakeChannel::Thickness == channel) {
        GeometricBakeRequest request;
        if (BakeChannel::GeometricAo == channel)
            request.geometricAo = true;
        else if (BakeChannel::BentNormal == channel)
            request.bentNormal = true;
        else if (BakeChannel::Curvature == channel)
            request.curvature = true;
        else
            request.thickness = true;
        GeometricBakeResult geom = bakeGeometricMapsImpl(input, options, request);
        if (stats)
            *stats = geom.stats;
        if (BakeChannel::GeometricAo == channel)
            return geom.geometricAo;
        if (BakeChannel::BentNormal == channel)
            return geom.bentNormal;
        if (BakeChannel::Curvature == channel)
            return geom.curvature;
        return geom.thickness;
    }
    BakeImage result;
    if (stats)
        *stats = TextureBakeStats();
    const std::vector<Vector3>& lowVertices = input.lowVertices ? *input.lowVertices : kNoVectors;
    const std::vector<std::vector<size_t>>& lowFaces = input.lowFaces ? *input.lowFaces : kNoFaces;
    const std::vector<Vector3>& highVertices = input.highVertices ? *input.highVertices : kNoVectors;
    const std::vector<std::vector<size_t>>& highTriangles = input.highTriangles ? *input.highTriangles : kNoFaces;
    const std::vector<std::vector<Vector2>>& highTriangleUvs = input.highTriangleUvs ? *input.highTriangleUvs : kNoCornerUvs;
    const std::vector<int>& highFaceMaterials = input.highFaceMaterials ? *input.highFaceMaterials : kNoIds;
    const std::vector<Vector3>& highVertexNormals = input.highVertexNormals ? *input.highVertexNormals : kNoVectors;
    const std::vector<Vector3>& lowVertexNormals = input.lowVertexNormals ? *input.lowVertexNormals : kNoVectors;
    const BakeImage& source = input.source ? *input.source : kNoImage;
    if (options.resolution == 0 || lowVertices.empty() || lowFaces.empty())
        return result;
    const size_t width = options.resolution;
    const size_t height = options.resolution;
    result.width = width;
    result.height = height;
    result.pixels.assign(width * height * 4, 0);

    ProjectionCacheData localProjection;
    const ProjectionCacheData* projection = nullptr;
    if (projectionCache && projectionCache->m_impl
        && projectionCacheMatches(projectionCache->m_impl->data, input, options)) {
        projection = &projectionCache->m_impl->data;
    } else {
        buildProjectionCacheData(input, options, &localProjection);
        if (localProjection.ready)
            projection = &localProjection;
    }
    if (nullptr == projection)
        return result;
    const baker_hitgrid::LowUvRaster& lowRaster = projection->lowRaster;
    const std::vector<baker_hitgrid::LowTriangle>& lowTriangles = lowRaster.triangles;
    const std::vector<int32_t>& owner = lowRaster.owner;

    // Height and ColorId are not sampled from an image, so a covered texel that
    // finds no projection has to read as "nothing here" instead of black -- the
    // dilation would otherwise smear that black into the atlas.
    if (BakeChannel::Height == channel || BakeChannel::ColorId == channel) {
        for (size_t texel = 0; texel < width * height; ++texel) {
            result.pixels[texel * 4] = kNeutralHeight;
            result.pixels[texel * 4 + 1] = kNeutralHeight;
            result.pixels[texel * 4 + 2] = kNeutralHeight;
            result.pixels[texel * 4 + 3] = 255;
        }
    }
    const bool collectDisplacement = BakeChannel::Height == channel;
    std::vector<float> displacementValues(collectDisplacement ? owner.size() : 0, 0.0f);
    std::vector<unsigned char> displacementCovered(collectDisplacement ? owner.size() : 0, 0);
    // Which texels this channel filled from a projection.  Written by exactly one
    // worker per texel, read afterwards in index order.
    std::vector<unsigned char> written(owner.size(), 0);
    const std::vector<int>& colorIds = (input.highFaceIds && !input.highFaceIds->empty())
        ? *input.highFaceIds
        : highFaceMaterials;

    size_t covered = 0;
    for (const int32_t value : owner) {
        if (value >= 0)
            ++covered;
    }
    std::atomic<size_t> projected { 0 };
    std::atomic<size_t> fallback { 0 };
    std::atomic<size_t> unmatched { 0 };
    tbb::parallel_for(tbb::blocked_range<size_t>(0, owner.size()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t texel = range.begin(); texel < range.end(); ++texel) {
                if (owner[texel] < 0)
                    continue;
                const baker_hitgrid::LowTriangle& triangle = lowTriangles[static_cast<size_t>(owner[texel])];
                baker_hitgrid::ProjectionHit hit;
                hit.triangle = projection->hitTriangles[texel];
                if (!hit.valid()) {
                    ++unmatched;
                    continue;
                }
                hit.bary[0] = projection->hitBary[texel * 3];
                hit.bary[1] = projection->hitBary[texel * 3 + 1];
                hit.bary[2] = projection->hitBary[texel * 3 + 2];
                hit.gated = projection->hitGated[texel] != 0;
                if (!hit.gated)
                    ++fallback;
                else
                    ++projected;

                // Channels that do not read the low-poly surface only need the
                // cached high-poly hit and its UV lookup; build the tangent
                // frame lazily so plain image transfers stay cheap.
                Vector3 p0;
                Vector3 p1;
                Vector3 p2;
                Vector3 point;
                Vector3 shadingNormal;
                if (BakeChannel::Normal == channel || BakeChannel::Height == channel
                    || BakeChannel::TangentNormalTransfer == channel
                    || BakeChannel::AnisotropyTransfer == channel) {
                    const baker_hitgrid::LowSurfacePoint sample
                        = baker_hitgrid::evaluateLowTexel(lowRaster, texel, lowVertices, lowVertexNormals);
                    p0 = lowVertices[triangle.v[0]];
                    p1 = lowVertices[triangle.v[1]];
                    p2 = lowVertices[triangle.v[2]];
                    point = sample.point;
                    shadingNormal = sample.shadingNormal;
                }
                if (BakeChannel::Normal == channel) {
                    const double du1 = triangle.uv[1].x() - triangle.uv[0].x();
                    const double dv1 = triangle.uv[1].y() - triangle.uv[0].y();
                    const double du2 = triangle.uv[2].x() - triangle.uv[0].x();
                    const double dv2 = triangle.uv[2].y() - triangle.uv[0].y();
                    Vector3 rawTangent = p0 * 0.0 + (p1 - p0) * dv2 - (p2 - p0) * dv1;
                    if (rawTangent.lengthSquared() < 1e-24)
                        rawTangent = p1 - p0;
                    Vector3 tangent = rawTangent - shadingNormal * Vector3::dotProduct(rawTangent, shadingNormal);
                    if (tangent.lengthSquared() < 1e-24) {
                        const Vector3 axis = std::fabs(shadingNormal.x()) < 0.9 ? Vector3(1.0, 0.0, 0.0) : Vector3(0.0, 1.0, 0.0);
                        tangent = Vector3::crossProduct(shadingNormal, axis);
                    }
                    tangent = tangent.normalized();
                    Vector3 bitangent = Vector3::crossProduct(shadingNormal, tangent);
                    const Vector3 uvBitangent = (p2 - p0) * du1 - (p1 - p0) * du2;
                    if (Vector3::dotProduct(bitangent, uvBitangent) < 0.0)
                        bitangent = -bitangent;
                    Vector3 highNormal = Vector3::crossProduct(p1 - p0, p2 - p0);
                    if (highVertexNormals.size() == highVertices.size()
                        && hit.triangle < highTriangles.size() && highTriangles[hit.triangle].size() == 3) {
                        const std::vector<size_t>& highTriangle = highTriangles[hit.triangle];
                        highNormal = highVertexNormals[highTriangle[0]] * hit.bary[0]
                            + highVertexNormals[highTriangle[1]] * hit.bary[1]
                            + highVertexNormals[highTriangle[2]] * hit.bary[2];
                    }
                    if (highNormal.lengthSquared() < 1e-24)
                        highNormal = shadingNormal;
                    highNormal = highNormal.normalized();
                    const Vector3 tangentNormal(Vector3::dotProduct(highNormal, tangent),
                        Vector3::dotProduct(highNormal, bitangent),
                        Vector3::dotProduct(highNormal, shadingNormal));
                    result.pixels[texel * 4] = static_cast<uint8_t>(std::clamp((tangentNormal.x() * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                    result.pixels[texel * 4 + 1] = static_cast<uint8_t>(std::clamp((tangentNormal.y() * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                    result.pixels[texel * 4 + 2] = static_cast<uint8_t>(std::clamp((tangentNormal.z() * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                    result.pixels[texel * 4 + 3] = 255;
                    written[texel] = 1;
                } else if (BakeChannel::Height == channel) {
                    if (hit.triangle < highTriangles.size() && highTriangles[hit.triangle].size() == 3) {
                        const std::vector<size_t>& highTriangle = highTriangles[hit.triangle];
                        if (highTriangle[0] < highVertices.size() && highTriangle[1] < highVertices.size()
                            && highTriangle[2] < highVertices.size()) {
                            const Vector3 highPoint = highVertices[highTriangle[0]] * hit.bary[0]
                                + highVertices[highTriangle[1]] * hit.bary[1]
                                + highVertices[highTriangle[2]] * hit.bary[2];
                            const double displacement = heightDisplacement(highPoint, point, shadingNormal);
                            if (std::isfinite(displacement)) {
                                displacementValues[texel] = static_cast<float>(displacement);
                                displacementCovered[texel] = 1;
                                written[texel] = 1;
                            }
                        }
                    }
                } else if (BakeChannel::ColorId == channel) {
                    uint8_t rgb[3] = { kNeutralHeight, kNeutralHeight, kNeutralHeight };
                    colorForId(hit.triangle < colorIds.size() ? colorIds[hit.triangle] : -1, rgb);
                    result.pixels[texel * 4] = rgb[0];
                    result.pixels[texel * 4 + 1] = rgb[1];
                    result.pixels[texel * 4 + 2] = rgb[2];
                    result.pixels[texel * 4 + 3] = 255;
                    written[texel] = 1;
                } else if (BakeChannel::TangentNormalTransfer == channel
                    || BakeChannel::AnisotropyTransfer == channel) {
                    Vector2 uv(0.0, 0.0);
                    if (hit.triangle < highTriangleUvs.size() && highTriangleUvs[hit.triangle].size() == 3) {
                        const std::vector<Vector2>& uvCorner = highTriangleUvs[hit.triangle];
                        uv = uvCorner[0] * hit.bary[0] + uvCorner[1] * hit.bary[1] + uvCorner[2] * hit.bary[2];
                    }
                    uint8_t sampled[4] = { 128, 128, 255, 255 };
                    sampleBilinear(source, uv.x(), uv.y(), false, sampled);
                    const auto buildFrame = [](const Vector3& a, const Vector3& b, const Vector3& c,
                                                const Vector2& uva, const Vector2& uvb, const Vector2& uvc,
                                                const Vector3& n, Vector3* outT, Vector3* outB) {
                        const double du1 = uvb.x() - uva.x();
                        const double dv1 = uvb.y() - uva.y();
                        const double du2 = uvc.x() - uva.x();
                        const double dv2 = uvc.y() - uva.y();
                        Vector3 rawT = (b - a) * dv2 - (c - a) * dv1;
                        if (rawT.lengthSquared() < 1e-24)
                            rawT = b - a;
                        Vector3 t = rawT - n * Vector3::dotProduct(rawT, n);
                        if (t.lengthSquared() < 1e-24) {
                            const Vector3 axis = std::fabs(n.x()) < 0.9 ? Vector3(1.0, 0.0, 0.0) : Vector3(0.0, 1.0, 0.0);
                            t = Vector3::crossProduct(n, axis);
                        }
                        t = t.normalized();
                        Vector3 bt = Vector3::crossProduct(n, t);
                        const Vector3 uvB = (c - a) * du1 - (b - a) * du2;
                        if (Vector3::dotProduct(bt, uvB) < 0.0)
                            bt = -bt;
                        *outT = t;
                        *outB = bt;
                    };
                    Vector3 lowT;
                    Vector3 lowB;
                    buildFrame(p0, p1, p2, triangle.uv[0], triangle.uv[1], triangle.uv[2], shadingNormal, &lowT, &lowB);
                    bool haveHighFrame = false;
                    Vector3 highT = lowT;
                    Vector3 highB = lowB;
                    Vector3 highN = shadingNormal;
                    if (hit.triangle < highTriangles.size() && highTriangles[hit.triangle].size() == 3
                        && hit.triangle < highTriangleUvs.size() && highTriangleUvs[hit.triangle].size() == 3) {
                        const std::vector<size_t>& ht = highTriangles[hit.triangle];
                        if (ht[0] < highVertices.size() && ht[1] < highVertices.size() && ht[2] < highVertices.size()) {
                            const Vector3& hp0 = highVertices[ht[0]];
                            const Vector3& hp1 = highVertices[ht[1]];
                            const Vector3& hp2 = highVertices[ht[2]];
                            if (highVertexNormals.size() == highVertices.size()) {
                                highN = highVertexNormals[ht[0]] * hit.bary[0]
                                    + highVertexNormals[ht[1]] * hit.bary[1]
                                    + highVertexNormals[ht[2]] * hit.bary[2];
                            } else {
                                highN = Vector3::crossProduct(hp1 - hp0, hp2 - hp0);
                            }
                            if (highN.lengthSquared() >= 1e-24) {
                                highN = highN.normalized();
                                const std::vector<Vector2>& huv = highTriangleUvs[hit.triangle];
                                buildFrame(hp0, hp1, hp2, huv[0], huv[1], huv[2], highN, &highT, &highB);
                                haveHighFrame = true;
                            }
                        }
                    }
                    if (BakeChannel::TangentNormalTransfer == channel && haveHighFrame) {
                        Vector3 srcN(static_cast<double>(sampled[0]) / 255.0 * 2.0 - 1.0,
                            static_cast<double>(sampled[1]) / 255.0 * 2.0 - 1.0,
                            static_cast<double>(sampled[2]) / 255.0 * 2.0 - 1.0);
                        if (srcN.lengthSquared() < 1e-12)
                            srcN = Vector3(0.0, 0.0, 1.0);
                        else
                            srcN = srcN.normalized();
                        Vector3 worldN = highT * srcN.x() + highB * srcN.y() + highN * srcN.z();
                        if (worldN.lengthSquared() < 1e-24)
                            worldN = shadingNormal;
                        else
                            worldN = worldN.normalized();
                        const Vector3 outTs(Vector3::dotProduct(worldN, lowT),
                            Vector3::dotProduct(worldN, lowB),
                            Vector3::dotProduct(worldN, shadingNormal));
                        result.pixels[texel * 4] = static_cast<uint8_t>(std::clamp((outTs.x() * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                        result.pixels[texel * 4 + 1] = static_cast<uint8_t>(std::clamp((outTs.y() * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                        result.pixels[texel * 4 + 2] = static_cast<uint8_t>(std::clamp((outTs.z() * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                        result.pixels[texel * 4 + 3] = 255;
                    } else if (BakeChannel::AnisotropyTransfer == channel && haveHighFrame) {
                        const double dx = static_cast<double>(sampled[0]) / 255.0 * 2.0 - 1.0;
                        const double dy = static_cast<double>(sampled[1]) / 255.0 * 2.0 - 1.0;
                        const double len2 = dx * dx + dy * dy;
                        if (len2 > 1e-12) {
                            const Vector3 worldDir = highT * dx + highB * dy;
                            double lx = Vector3::dotProduct(worldDir, lowT);
                            double ly = Vector3::dotProduct(worldDir, lowB);
                            const double outLen = std::sqrt(lx * lx + ly * ly);
                            if (outLen > 1e-12) {
                                lx /= outLen;
                                ly /= outLen;
                                result.pixels[texel * 4] = static_cast<uint8_t>(std::clamp((lx * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                                result.pixels[texel * 4 + 1] = static_cast<uint8_t>(std::clamp((ly * 0.5 + 0.5) * 255.0, 0.0, 255.0));
                            } else {
                                result.pixels[texel * 4] = sampled[0];
                                result.pixels[texel * 4 + 1] = sampled[1];
                            }
                        } else {
                            result.pixels[texel * 4] = sampled[0];
                            result.pixels[texel * 4 + 1] = sampled[1];
                        }
                        result.pixels[texel * 4 + 2] = sampled[2];
                        result.pixels[texel * 4 + 3] = sampled[3];
                    } else {
                        result.pixels[texel * 4] = sampled[0];
                        result.pixels[texel * 4 + 1] = sampled[1];
                        result.pixels[texel * 4 + 2] = sampled[2];
                        result.pixels[texel * 4 + 3] = sampled[3];
                    }
                    written[texel] = 1;
                } else {
                    Vector2 uv(0.0, 0.0);
                    if (hit.triangle < highTriangleUvs.size() && highTriangleUvs[hit.triangle].size() == 3) {
                        const std::vector<Vector2>& uvCorner = highTriangleUvs[hit.triangle];
                        uv = uvCorner[0] * hit.bary[0] + uvCorner[1] * hit.bary[1] + uvCorner[2] * hit.bary[2];
                    }
                    // The source alpha is copied through: a MASK/BLEND material (hair,
                    // leaves, eyelashes) is cut out by alpha == 0, and forcing it to 255
                    // makes the hole opaque.  Coverage lives in owner[]/filled[].
                    const bool srgbSource = BakeChannel::BaseColor == channel || BakeChannel::Emissive == channel;
                    sampleBilinear(source, uv.x(), uv.y(), srgbSource, &result.pixels[texel * 4]);
                    written[texel] = 1;
                }
            }
        });

    if (BakeChannel::Height == channel) {
        // Normalize over the material's own range, serially: the reduction must
        // not depend on how many workers ran (--threads 1 and N agree byte for
        // byte only if this pass is ordered).
        double minimum = 0.0;
        double maximum = 0.0;
        bool any = false;
        for (size_t texel = 0; texel < displacementCovered.size(); ++texel) {
            if (!displacementCovered[texel])
                continue;
            const double value = static_cast<double>(displacementValues[texel]);
            if (!any) {
                minimum = value;
                maximum = value;
                any = true;
            } else {
                minimum = std::min(minimum, value);
                maximum = std::max(maximum, value);
            }
        }
        for (size_t texel = 0; texel < displacementCovered.size(); ++texel) {
            if (!displacementCovered[texel])
                continue;
            const uint8_t encoded = encodeHeight(static_cast<double>(displacementValues[texel]), minimum, maximum);
            result.pixels[texel * 4] = encoded;
            result.pixels[texel * 4 + 1] = encoded;
            result.pixels[texel * 4 + 2] = encoded;
            result.pixels[texel * 4 + 3] = 255;
        }
    }

    // Coverage travels with the image: the same mask that says "this texel has
    // data" is what the ORM pack reads, so it never has to guess from alpha.
    std::vector<unsigned char> coveredTexels = written;
    size_t dilated = 0;
    if (options.dilationPixels > 0) {
        std::vector<size_t> frontier;
        frontier.reserve(covered);
        for (size_t texel = 0; texel < owner.size(); ++texel) {
            if (owner[texel] >= 0)
                frontier.push_back(texel);
        }
        std::vector<unsigned char> filled(owner.size(), 0);
        for (const size_t texel : frontier)
            filled[texel] = 1;
        const int offsets[8][2] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 }, { -1, -1 }, { 1, -1 }, { -1, 1 }, { 1, 1 } };
        for (int step = 0; step < options.dilationPixels && !frontier.empty(); ++step) {
            std::vector<size_t> next;
            next.reserve(frontier.size() * 4);
            for (const size_t texel : frontier) {
                const int px = static_cast<int>(texel % width);
                const int py = static_cast<int>(texel / width);
                for (const auto& offset : offsets) {
                    const int nx = px + offset[0];
                    const int ny = py + offset[1];
                    if (nx < 0 || ny < 0 || nx >= static_cast<int>(width) || ny >= static_cast<int>(height))
                        continue;
                    const size_t neighbour = static_cast<size_t>(ny) * width + nx;
                    if (filled[neighbour])
                        continue;
                    filled[neighbour] = 1;
                    result.pixels[neighbour * 4] = result.pixels[texel * 4];
                    result.pixels[neighbour * 4 + 1] = result.pixels[texel * 4 + 1];
                    result.pixels[neighbour * 4 + 2] = result.pixels[texel * 4 + 2];
                    result.pixels[neighbour * 4 + 3] = result.pixels[texel * 4 + 3];
                    coveredTexels[neighbour] = coveredTexels[texel];
                    next.push_back(neighbour);
                    ++dilated;
                }
            }
            frontier.swap(next);
        }
    }

    size_t writtenTexels = 0;
    for (const unsigned char value : written) {
        if (value)
            ++writtenTexels;
    }
    result.coverage = std::move(coveredTexels);
    if (stats) {
        stats->texels = width * height;
        stats->covered = covered;
        stats->projected = projected.load();
        stats->fallback = fallback.load();
        stats->unmatched = unmatched.load();
        stats->dilated = dilated;
        stats->written = writtenTexels;
    }
    return result;
}

BakeImage TextureBaker::bakeChannel(BakeChannel channel, const TextureBakeInput& input,
    const TextureBakeOptions& options, TextureBakeStats* stats,
    const BakeProjectionCache* projectionCache)
{
    return bake(input, channel, options, stats, projectionCache);
}

void TextureBaker::buildProjectionCache(const TextureBakeInput& input,
    const TextureBakeOptions& options, BakeProjectionCache* cache)
{
    if (nullptr == cache)
        return;
    cache->m_impl = std::make_unique<BakeProjectionCache::Impl>();
    buildProjectionCacheData(input, options, &cache->m_impl->data);
}

GeometricBakeResult TextureBaker::bakeGeometricMaps(
    const TextureBakeInput& input,
    const TextureBakeOptions& options,
    const GeometricBakeRequest& request)
{
    return bakeGeometricMapsImpl(input, options, request);
}

TextureBaker::ChannelBakeResult TextureBaker::bakeBaseColor(const ChannelBakeRequest& request)
{
    ChannelBakeResult baked;
    baked.image = bake(request.input, BakeChannel::BaseColor, request.options, &baked.stats,
        request.projectionCache);
    return baked;
}

TextureBaker::ChannelBakeResult TextureBaker::bakeNormalMap(const ChannelBakeRequest& request)
{
    ChannelBakeResult baked;
    baked.image = bake(request.input, BakeChannel::Normal, request.options, &baked.stats,
        request.projectionCache);
    return baked;
}

BakeImage TextureBaker::bakeBaseColor(
    const std::vector<Vector3>& lowVertices,
    const std::vector<std::vector<size_t>>& lowFaces,
    const std::vector<std::vector<Vector2>>& lowFaceUvs,
    const std::vector<int>& lowFaceMaterials,
    int material,
    const std::vector<Vector3>& highVertices,
    const std::vector<std::vector<size_t>>& highTriangles,
    const std::vector<std::vector<Vector2>>& highTriangleUvs,
    const std::vector<int>& highFaceMaterials,
    const BakeImage& source,
    const TextureBakeOptions& options,
    TextureBakeStats* stats)
{
    const ChannelBakeResult baked = bakeBaseColor(ChannelBakeRequest {
        .input = TextureBakeInput {
            .lowVertices = &lowVertices,
            .lowFaces = &lowFaces,
            .lowFaceUvs = &lowFaceUvs,
            .lowFaceMaterials = &lowFaceMaterials,
            .material = material,
            .highVertices = &highVertices,
            .highTriangles = &highTriangles,
            .highTriangleUvs = &highTriangleUvs,
            .highFaceMaterials = &highFaceMaterials,
            .source = &source,
        },
        .options = options,
    });
    if (nullptr != stats)
        *stats = baked.stats;
    return baked.image;
}

BakeImage TextureBaker::bakeNormalMap(
    const std::vector<Vector3>& lowVertices,
    const std::vector<std::vector<size_t>>& lowFaces,
    const std::vector<std::vector<Vector2>>& lowFaceUvs,
    const std::vector<int>& lowFaceMaterials,
    int material,
    const std::vector<Vector3>& highVertices,
    const std::vector<std::vector<size_t>>& highTriangles,
    const std::vector<std::vector<Vector2>>& highTriangleUvs,
    const std::vector<int>& highFaceMaterials,
    const std::vector<Vector3>& highVertexNormals,
    const std::vector<Vector3>& lowVertexNormals,
    const TextureBakeOptions& options,
    TextureBakeStats* stats)
{
    const ChannelBakeResult baked = bakeNormalMap(ChannelBakeRequest {
        .input = TextureBakeInput {
            .lowVertices = &lowVertices,
            .lowFaces = &lowFaces,
            .lowFaceUvs = &lowFaceUvs,
            .lowFaceMaterials = &lowFaceMaterials,
            .material = material,
            .highVertices = &highVertices,
            .highTriangles = &highTriangles,
            .highTriangleUvs = &highTriangleUvs,
            .highFaceMaterials = &highFaceMaterials,
            .highVertexNormals = &highVertexNormals,
            .lowVertexNormals = &lowVertexNormals,
        },
        .options = options,
    });
    if (nullptr != stats)
        *stats = baked.stats;
    return baked.image;
}

} // namespace AutoRemesher
