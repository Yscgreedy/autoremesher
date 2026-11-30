#ifndef AUTO_REMESHER_TEXTUREBAKER_H
#define AUTO_REMESHER_TEXTUREBAKER_H
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>
#include <cstdint>
#include <vector>

namespace AutoRemesher {

// A baked image, RGBA8, row 0 at v = 0 (bottom-left).  The CLI flips it once
// when it writes a PNG for glTF, whose origin is top-left.
struct BakeImage {
    size_t width = 0;
    size_t height = 0;
    std::vector<uint8_t> pixels;

    bool valid() const
    {
        return width > 0 && height > 0 && pixels.size() == width * height * 4;
    }
};

struct TextureBakeOptions {
    size_t resolution = 1024;
    // cos of the angle a high-poly face normal may differ from the low-poly
    // texel normal before the candidate is rejected.  0.5 = 60 degrees.
    double normalCosine = 0.5;
    bool requireSameMaterial = true;
    int dilationPixels = 16;
};

struct TextureBakeStats {
    size_t texels = 0;
    size_t covered = 0;
    size_t projected = 0;
    size_t fallback = 0;
    size_t unmatched = 0;
    size_t dilated = 0;
};

// Re-bakes one material's base colour from a high-poly surface onto the low-poly
// UV atlas.  The low mesh is rasterised into the target resolution; each covered
// texel is projected onto the nearest high-poly triangle (same material and a
// compatible normal first, plain nearest as a counted fallback) and the source
// image is sampled at the projected UV.  Uncovered texels receive the nearest
// valid colour for dilationPixels steps, so a mipmap does not sample black.
enum class BakeChannel {
    BaseColor = 0,
    Normal = 1,
};

class TextureBaker {
public:
    // highTriangleUvs has three entries per high triangle (corner UVs).
    // highFaceMaterials may be empty; source is sampled with v = 0 at row 0.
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

    // Tangent-space normal map in the glTF/OpenGL convention (+Y up).  The low
    // frame is built from the same per-triangle UV gradient the TANGENT export
    // uses, around the low mesh's *interpolated vertex normal* (lowVertexNormals,
    // one entry per low vertex): that is the NORMAL the writer exports, so the
    // bake and the renderer build the same frame.  The high normal is the
    // interpolated vertex normal when supplied, otherwise the high triangle's
    // geometric normal.  Uncovered texels are dilated by nearest-copy, so the
    // neutral (128,128,255) is not smeared.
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
    static BakeImage bake(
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
        const BakeImage& source,
        BakeChannel channel,
        const TextureBakeOptions& options,
        TextureBakeStats* stats);
};

}
#endif
