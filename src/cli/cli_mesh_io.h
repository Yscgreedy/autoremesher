/*
 * AutoRemesher headless CLI - OBJ/density/skin/geometry IO declarations.
 */
#ifndef AUTO_REMESHER_CLI_MESH_IO_H
#define AUTO_REMESHER_CLI_MESH_IO_H

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/Vector2>
#include <AutoRemesher/Vector3>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cli {

struct GeometryExtent {
    double area = 0.0;
    double volume = 0.0;
    AutoRemesher::Vector3 minimum;
    AutoRemesher::Vector3 maximum;
    double diagonal = 0.0;
    size_t degenerateEdges = 0;
};

struct UnitGuess {
    const char* name = "unknown";
    double scaleToMm = 1.0;
};

bool loadObj(const std::string& path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* triangles,
    std::string* error,
    std::vector<AutoRemesher::Vector3>* vertexColors = nullptr,
    std::vector<int>* faceMaterialIds = nullptr,
    std::vector<std::string>* materialNames = nullptr,
    // Repairs the reader had to make to keep going: a corner that named a vertex
    // which does not exist (dropped, the face is triangulated from what is left) and
    // a face with fewer than three usable vertices (skipped entirely).  Both used to
    // be invisible unless *every* face failed; the caller now warns when they happen.
    size_t* droppedCorners = nullptr,
    size_t* skippedFaces = nullptr,
    // OBJ `g` / `o` face groups: one id per triangle, in a namespace of their own.
    // Deliberately separate from faceMaterialIds/materialNames - a group is not a
    // material, and a file that carries both must not have the two channels merged.
    std::vector<int>* faceGroupIds = nullptr,
    std::vector<std::string>* groupNames = nullptr,
    // Counts of the names the file carried, whether or not the caller asked for
    // the arrays: --check-only reports them and hints about --material-boundaries.
    size_t* materialGroupCount = nullptr,
    size_t* objectGroupCount = nullptr,
    // OBJ vt sampled per face corner (three entries per triangle) and the first
    // mtllib name, as written in the file.  Both are optional: a caller that
    // only needs geometry pays nothing, and the historical byte-for-byte OBJ
    // output is untouched because the writer never reads them.
    std::vector<std::vector<AutoRemesher::Vector2>>* faceCornerUvs = nullptr,
    std::string* mtlLib = nullptr,
    // Optional OBJ vn sampled per face corner (three entries per triangle) for
    // Phong upsampling; nullptr skips reading vn lines entirely.
    std::vector<AutoRemesher::Vector3>* faceCornerNormals = nullptr);

std::vector<double> vertexColorsToDensityWeights(std::span<const AutoRemesher::Vector3> colors);
bool loadDensityMap(const std::string& path,
    size_t expectedCount,
    std::vector<double>* weights,
    std::string* error);
bool loadSkinningFile(const std::string& path,
    size_t expectedVertices,
    AutoRemesher::SkinningData* out,
    std::string* error);
bool loadObjPolygons(const std::string& path,
    std::vector<AutoRemesher::Vector3>* vertices,
    std::vector<std::vector<size_t>>* faces,
    std::vector<std::vector<AutoRemesher::Vector2>>* faceUvs,
    std::string* error);
GeometryExtent measureGeometry(std::span<const AutoRemesher::Vector3> vertices,
    std::span<const std::vector<size_t>> triangles);
UnitGuess guessUnit(double diagonal);
UnitGuess resolveUnit(std::string_view hint, double diagonal);
std::vector<AutoRemesher::Vector3> computeVertexNormals(
    std::span<const AutoRemesher::Vector3> vertices,
    std::span<const std::vector<size_t>> faces);
bool replaceFile(const std::string& from, const std::string& to);
bool writeObj(const std::string& path,
    std::span<const AutoRemesher::Vector3> vertices,
    std::span<const std::vector<size_t>> faces,
    std::span<const AutoRemesher::Vector2> vertexUvs,
    std::span<const std::vector<AutoRemesher::Vector2>> faceUvs,
    std::span<const AutoRemesher::Vector3> normals,
    const std::string& mode,
    std::string* uvMode,
    size_t* writtenUvs,
    std::string* error,
    const std::vector<int>* faceMaterialIds = nullptr,
    const std::vector<std::string>* materialNames = nullptr,
    // `g <name>` lines for an OBJ that carries face groups.  The arrays are per
    // face, so the writer emits them only when they line up with `faces`; the
    // remeshed output has no group partition, and a stale one must not be written.
    const std::vector<int>* faceGroupIds = nullptr,
    const std::vector<std::string>* groupNames = nullptr,
    // The mtllib line to emit (the .mtl file the caller just wrote), or null.
    const std::string* mtlLib = nullptr);
std::string defaultOutputPath(const std::string& input);

struct OutputNormalizationStats {
    bool applied = false;
    bool skippedSkinned = false;
    std::array<double, 16> matrix = {
        1.0,
        0.0,
        0.0,
        0.0,
        0.0,
        1.0,
        0.0,
        0.0,
        0.0,
        0.0,
        1.0,
        0.0,
        0.0,
        0.0,
        0.0,
        1.0,
    };
    std::array<double, 9> rotation = {
        1.0,
        0.0,
        0.0,
        0.0,
        1.0,
        0.0,
        0.0,
        0.0,
        1.0,
    };
};

OutputNormalizationStats computeOutputNormalization(
    std::span<const AutoRemesher::Vector3> vertices,
    std::string_view upAxis,
    double normalizeScale,
    std::string_view pivot);
void rotateNormals(std::vector<AutoRemesher::Vector3>* normals,
    const std::array<double, 9>& rotation);

} // namespace cli

#endif
