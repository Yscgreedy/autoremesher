#ifndef AUTO_REMESHER_TEXTUREBAKER_H
#define AUTO_REMESHER_TEXTUREBAKER_H
#include <AutoRemesher/TangentSpace>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <cstdint>
#include <memory>
#include <vector>

namespace AutoRemesher {

enum class BakeAddressMode { ClampToEdge,
    Repeat,
    MirroredRepeat };

// RGBA8 pixels indexed so row 0 is v = 0.  The caller supplies rows in its
// UV convention (top row first for glTF, bottom row first for OBJ).
struct BakeImage {
    size_t width = 0;
    size_t height = 0;
    std::vector<uint8_t> pixels;
    // One entry per texel: 1 when the bake produced a value there (projected,
    // fallback or dilated), 0 when it did not.  A consumer that has to tell "no
    // data" from black -- the ORM pack, a mip gutter -- reads this instead of
    // guessing from alpha, which belongs to the material and is often 0 on a
    // perfectly valid occlusion or roughness sample.  Empty means "not recorded"
    // and every texel is then treated as covered.
    std::vector<uint8_t> coverage;
    // Used when the image is a bake *source*, not when it is a result.
    BakeAddressMode wrapU = BakeAddressMode::ClampToEdge;
    BakeAddressMode wrapV = BakeAddressMode::ClampToEdge;

    bool valid() const
    {
        return width > 0 && height > 0 && pixels.size() == width * height * 4;
    }

    bool covered(size_t texel) const
    {
        return coverage.empty() || texel >= coverage.size() || coverage[texel] != 0;
    }
};

struct TextureBakeOptions {
    size_t resolution = 1024;
    // cos of the angle a high-poly face normal may differ from the low-poly
    // texel normal before the candidate is rejected.  0.5 = 60 degrees.
    double normalCosine = 0.5;
    bool requireSameMaterial = true;
    int dilationPixels = 16;
    // Ray-casting options for geometric derived maps (AO, BentNormal, Thickness).
    // rayMaxDistance <= 0.0 selects an automatic fraction of the high-poly bbox
    // diagonal (0.25 * diag for AO/BentNormal, 1.0 * diag for Thickness).
    int raySamples = 32;
    double rayMaxDistance = 0.0;
    double rayBias = 1e-4;
};

// Geometry shared by every channel of one material: the low-poly UV raster
// (owner / barycentrics) and the nearest high-poly projection (triangle /
// barycentrics / gating) are computed once and reused by all channels of that
// material.  The cache is keyed by the surfaces, material and projection
// options; a bake given a cache that does not match its input falls back to the
// uncached path instead of reusing stale data.  Move-only; the implementation is
// private so the layout can change without touching callers.
class BakeProjectionCache {
public:
    BakeProjectionCache();
    ~BakeProjectionCache();
    BakeProjectionCache(BakeProjectionCache&&) noexcept;
    BakeProjectionCache& operator=(BakeProjectionCache&&) noexcept;
    BakeProjectionCache(const BakeProjectionCache&) = delete;
    BakeProjectionCache& operator=(const BakeProjectionCache&) = delete;

    // True when the last build produced a usable raster and projection.  A
    // cache for an empty input is not usable, which makes the baker keep the
    // historical empty-image result for that input.
    bool valid() const;
    bool hasProjectedTexels() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    friend class TextureBaker;
};

struct TextureBakeStats {
    size_t texels = 0;
    size_t covered = 0;
    size_t projected = 0;
    size_t fallback = 0;
    size_t unmatched = 0;
    // Texels the dilation pass filled from a neighbour.  The single-channel
    // bakes count them; bakeGeometricMaps dilates its channels but leaves this
    // at 0, so read "written" there when the filled area matters.
    size_t dilated = 0;
    // Texels this channel actually filled from a projection.  Unlike covered --
    // which counts what the *raster* covered, before projection -- this is the
    // channel's own yield, so a Height or ColorId bake that matched nothing can
    // be reported instead of looking busy.
    size_t written = 0;
};

// Which channel of a material a bake produces.  The channel decides everything
// that is not geometry: the colour space the source is read in and the encoding
// the result is written with.  BaseColor and Emissive are sRGB textures, so they
// are decoded before the bilinear taps are blended and encoded again afterwards;
// every other channel is linear and is copied straight through.
enum class BakeChannel {
    BaseColor = 0,
    Normal = 1,
    Emissive = 2,
    // glTF: G = roughness, B = metallic, R unused.
    MetallicRoughness = 3,
    // glTF: R = occlusion, G/B unused.
    Occlusion = 4,
    // Height/Displacement along the shading normal, normalized over the material.
    Height = 5,
    // Deterministic pseudo colour per high-poly id (material, or top-1 joint).
    ColorId = 6,
    // Geometric derived channels from the high-poly BVH and surface curvature.
    GeometricAo = 7,
    BentNormal = 8,
    Curvature = 9,
    Thickness = 10,
    // Re-projected tangent-space normal map (e.g. KHR_materials_clearcoat.clearcoatNormalTexture).
    TangentNormalTransfer = 11,
    // Re-projected tangent-space anisotropy direction + strength (KHR_materials_anisotropy).
    AnisotropyTransfer = 12,
};

struct GeometricBakeRequest {
    bool geometricAo = false;
    bool bentNormal = false;
    bool curvature = false;
    bool thickness = false;
};

struct GeometricBakeResult {
    BakeImage geometricAo;
    BakeImage bentNormal;
    BakeImage curvature;
    BakeImage thickness;
    // Physical maximum distance used to normalize thickness (for KHR_materials_volume.thicknessFactor).
    double thicknessMaxDistance = 0.0;
    TextureBakeStats stats;
};

// Everything a channel is allowed to read: the two surfaces plus the optional
// per-corner / per-vertex attributes.  One struct rather than thirteen
// positional parameters, so a new channel is a new enum value instead of another
// entry point with the same thirteen arguments in the same order.
struct TextureBakeInput {
    // Low-poly (remeshed) surface and its per-corner UVs, one entry per face.
    const std::vector<Vector3>* lowVertices = nullptr;
    const std::vector<std::vector<size_t>>* lowFaces = nullptr;
    const std::vector<std::vector<Vector2>>* lowFaceUvs = nullptr;
    const std::vector<int>* lowFaceMaterials = nullptr;
    // The material slot to bake.  A face whose slot differs is skipped; when the
    // mesh carries no per-face slots every face is baked.  The historical rule
    // holds: -1 is not a wildcard, it simply matches no slot.
    int material = -1;
    // High-poly source: triangles, their corner UVs (three per triangle) and
    // their material slots.  The UVs are only needed by the channels that sample
    // an image.
    const std::vector<Vector3>* highVertices = nullptr;
    const std::vector<std::vector<size_t>>* highTriangles = nullptr;
    const std::vector<std::vector<Vector2>>* highTriangleUvs = nullptr;
    const std::vector<int>* highFaceMaterials = nullptr;
    // Interpolated high vertex normals (smooth normal source) and the low
    // mesh's own vertex normals (the frame the renderer will use).
    const std::vector<Vector3>* highVertexNormals = nullptr;
    const std::vector<Vector3>* lowVertexNormals = nullptr;
    // Split low-mesh normals (#100), one entry per face corner with the same
    // layout as lowFaceUvs.  When present and aligned with a face it replaces
    // lowVertexNormals for that face's rasterised triangles, so the normal map
    // frame is built from the exact NORMAL values the writer exported at a
    // hard edge instead of the smooth per-vertex average.
    const std::vector<std::vector<Vector3>>* lowFaceCornerNormals = nullptr;
    // The source image for BaseColor/Emissive/MetallicRoughness/Occlusion.
    const BakeImage* source = nullptr;
    // One id per high triangle for ColorId.  When empty, highFaceMaterials (the
    // material ids) fill the same role; when both are empty every texel gets the
    // neutral "unknown" colour.
    const std::vector<int>* highFaceIds = nullptr;
    // Optional low-poly export tangents. Missing or mismatched faces retain the
    // per-triangle basis. Only normal-map channels consume this stream.
    const std::vector<std::vector<UvTangent>>* lowFaceTangents = nullptr;
};

// Re-bakes one channel of one material from a high-poly surface onto the
// low-poly UV atlas.  The low mesh is rasterised into the target resolution;
// each covered texel is projected onto the nearest high-poly triangle (same
// material and a compatible normal first, plain nearest as a counted fallback)
// and the channel is written from that hit.  Uncovered texels receive the
// nearest valid value for dilationPixels steps, so a mipmap does not sample
// black.  Deterministic: the same input produces the same bytes on any thread
// count, because every texel is written by exactly one worker and the
// reductions run in index order.
class TextureBaker {
public:
    // Builds the shared projection cache once for one material.  A null cache
    // pointer is a no-op; on an empty input the cache stays invalid and bakes
    // fall back to the historical path.
    static void buildProjectionCache(const TextureBakeInput& input,
        const TextureBakeOptions& options, BakeProjectionCache* cache);

    static BakeImage bakeChannel(BakeChannel channel,
        const TextureBakeInput& input,
        const TextureBakeOptions& options,
        TextureBakeStats* stats,
        const BakeProjectionCache* projectionCache = nullptr);

    // Single-pass geometric map baker: rasterizes the low-poly UV layout once,
    // projects onto the high-poly surface, and evaluates all requested geometric
    // channels (AO + Bent Normal share a single cosine-weighted hemisphere pass).
    static GeometricBakeResult bakeGeometricMaps(
        const TextureBakeInput& input,
        const TextureBakeOptions& options,
        const GeometricBakeRequest& request);

    // Everything one single-channel bake reads: the same low/high pair a
    // multi-channel pass uses, plus the options.  Named so the twelve-argument
    // positional call cannot put the high UV table where the high normal table
    // belongs -- both are vectors, both compile.
    struct ChannelBakeRequest {
        // The low (remeshed) and high (source) surfaces, the material slot to
        // bake, and the source image for the channels that sample one.  See
        // TextureBakeInput for the field-by-field contract.
        TextureBakeInput input;
        TextureBakeOptions options;
        // Optional geometry cache built for this input's material/resolution;
        // a mismatched cache is ignored and the bake runs uncached.
        const BakeProjectionCache* projectionCache = nullptr;
    };

    // What one channel bake produced: the image, and the counters the caller used
    // to ask for through an out-parameter.  Defined together because a bake that
    // is reported without its stats (or the reverse) is not useful.
    struct ChannelBakeResult {
        BakeImage image;
        TextureBakeStats stats;
    };

    // Main entry points: one request in, image plus stats out.  A request whose
    // .input.lowVertices (or the pointers that bake needs) is null yields an
    // invalid image instead of reading a null table.
    static ChannelBakeResult bakeBaseColor(const ChannelBakeRequest& request);

    // Tangent-space normal map in the glTF/OpenGL convention (+Y up).
    // Uses interpolated corner tangents when a low-face tangent stream is supplied.
    // The frame uses the interpolated low shading normal, including split
    // corner normals when present.  Source normals are interpolated when
    // usable, otherwise the hit high triangle's geometric normal is used.
    static ChannelBakeResult bakeNormalMap(const ChannelBakeRequest& request);

    // Single-channel entry points kept for callers that only want one map; they
    // fill a ChannelBakeRequest and forward.  Kept positionally identical so
    // existing call sites keep compiling unchanged.
    static BakeImage bakeBaseColor(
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
        TextureBakeStats* stats);

    static BakeImage bakeNormalMap(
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
        TextureBakeStats* stats);

private:
    static BakeImage bake(const TextureBakeInput& input,
        BakeChannel channel,
        const TextureBakeOptions& options,
        TextureBakeStats* stats,
        const BakeProjectionCache* projectionCache);
};

}
#endif
