/*
 * AutoRemesher headless CLI - OBJ/density/skin/geometry IO declarations.
 */
#ifndef AUTO_REMESHER_CLI_MESH_IO_H
#define AUTO_REMESHER_CLI_MESH_IO_H

#include "cli_export_stream.h"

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

// ---------------------------------------------------------------------- OBJ in
// Everything loadObj() needs, named.  A caller names the channels it will consume
// and gets the whole read back in one ObjLoadResult, so no slot means "the
// twelfth out-parameter".
//
// The channel flags are opt-in because they are not free: reading vt or vn
// changes how every face corner is tokenised, and a caller that only needs
// positions and triangles should not pay for either.  A channel that was not
// requested stays empty in the result.
struct ObjLoadRequest {
    std::string path;
    // The optional `v x y z r g b` tail; 0-255 integers are scaled down to 0-1.
    bool readVertexColors = false;
    // usemtl: one id per triangle plus the name table those ids index.
    bool readFaceMaterials = true;
    // `g` / `o`: one id per triangle plus a name table of their own.  Kept
    // separate from the material channel on purpose - a group is not a
    // material, and a file that carries both must not have the two merged.
    bool readFaceGroups = true;
    // vt sampled per face corner (three entries per triangle).  All or nothing:
    // a mesh with some corners lacking vt leaves the whole channel empty, since
    // half a UV channel bakes with arbitrary zeros on the other half.
    bool readFaceCornerUvs = true;
    // vn sampled per face corner (three entries per triangle), for Phong
    // upsampling.  Off by default: it is the only reason to keep a normal table
    // alive while parsing, and the remesher never consumes it.
    bool readFaceCornerNormals = false;
    // The first mtllib name, as written in the file.
    bool readMtlLib = true;
    // OBJ `s` smoothing groups, one id per triangle (0 = `s off`).  Off by
    // default: the remesher does not consume them, only input-side feature
    // extraction and the check/report paths ask for the channel.
    bool readSmoothingGroups = false;
};

// What the read produced, including the repairs the reader made to keep going.
struct ObjLoadResult {
    std::vector<AutoRemesher::Vector3> vertices;
    // Triangulated faces, in input winding. Convex faces keep the original fan.
    std::vector<std::vector<size_t>> triangles;
    std::vector<AutoRemesher::Vector3> vertexColors;
    std::vector<int> faceMaterialIds;
    std::vector<std::string> materialNames;
    std::vector<int> faceGroupIds;
    std::vector<std::string> groupNames;
    std::vector<std::vector<AutoRemesher::Vector2>> faceCornerUvs;
    std::vector<AutoRemesher::Vector3> faceCornerNormals;
    // `s` smoothing group per triangle and the count of distinct positive group
    // ids the file named.  Empty when readSmoothingGroups was not requested.
    std::vector<int> faceSmoothingGroupIds;
    size_t smoothingGroupCount = 0;
    std::string mtlLib;
    // A corner that named a vertex which does not exist (dropped; the face is
    // triangulated from what is left) and an invalid or degenerate polygon
    // (skipped entirely). The caller warns when either happens, so a
    // damaged file is not silently smaller than the one that was handed in.
    size_t droppedCorners = 0;
    size_t skippedFaces = 0;
    // How many names the file carried, whether or not the arrays were asked
    // for: --check-only reports them and hints about --material-boundaries.
    size_t materialGroupCount = 0;
    size_t objectGroupCount = 0;
    // Why the read failed; empty when it did not.
    std::string error;
};

bool loadObj(const ObjLoadRequest& request, ObjLoadResult* result);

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
// --------------------------------------------------------------------- OBJ out
// The mesh to write and the channels it carries.  Every per-face array is a
// span, so "this mesh has no material partition" is an empty span rather than a
// nullptr sentinel the writer had to test for.
struct ObjWriteRequest {
    std::string path;
    std::span<const AutoRemesher::Vector3> vertices;
    std::span<const std::vector<size_t>> faces;
    std::span<const AutoRemesher::Vector2> vertexUvs;
    std::span<const std::vector<AutoRemesher::Vector2>> faceUvs;
    std::span<const AutoRemesher::Vector3> normals;
    // Per-face-corner normals (#100).  When aligned with `faces` the writer
    // emits one vn per corner and references those indices from the faces,
    // which is how a hard edge keeps two normals on one shared vertex.
    std::span<const std::vector<AutoRemesher::Vector3>> faceCornerNormals;
    // Per-face OBJ smoothing group (1-based; 0 emits `s off`).  Empty in the
    // default mode so the historical output carries no s lines.
    std::span<const int> faceSmoothingGroups;
    // The channel the caller asked for: "vertex", "corner", "hybrid", or
    // anything else for no vt at all.  See ObjWriteResult::uvMode for the
    // channel the file actually got.
    std::string uvMode;
    // The material and group partitions, one id per face.  The writer emits them
    // only when they line up with `faces`: the remeshed output has no group
    // partition, and a stale one must not be written.
    std::span<const int> faceMaterialIds;
    std::span<const std::string> materialNames;
    std::span<const int> faceGroupIds;
    std::span<const std::string> groupNames;
    // The mtllib line to emit (the .mtl file the caller just wrote), or empty.
    std::string_view mtlLib;
};

// What the file ended up carrying: the per-face UV heuristic can move a run from
// "vertex" to "hybrid" without the caller asking, and the report quotes this.
struct ObjWriteResult {
    std::string uvMode = "none";
    // vt lines written: the per-vertex ones first, the per-corner ones after.
    size_t writtenUvs = 0;
    // Why the write failed; empty when it did not.
    std::string error;
    ExportFileError fileError;
};

bool writeObj(const ObjWriteRequest& request, ObjWriteResult* result);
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
