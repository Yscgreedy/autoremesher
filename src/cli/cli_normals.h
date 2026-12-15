/*
 * AutoRemesher headless CLI - output shading normals (#100).
 *
 * The remeshed mesh is a shared-vertex quad mesh: every quad corner names one
 * vertex.  Shading normals are a separate channel, and hard-surface output
 * needs two things the historical per-vertex Newell average could not express:
 * a normal split at a crease (one corner per side) and a smoothing-group
 * partition whose connected regions become OBJ `s` groups.  This module owns
 * those derivations so the OBJ writer, the glTF writer and the texture baker
 * all read one answer.
 */
#ifndef AUTO_REMESHER_CLI_NORMALS_H
#define AUTO_REMESHER_CLI_NORMALS_H

#include <AutoRemesher/Vector3>

#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

namespace cli {

enum class NormalMode {
    Smooth,
    HardEdge,
    FaceWeighted,
};

// "smooth" | "hard-edge" | "face-weighted"; returns false on any other word so
// the parser can refuse it with a precise message.
bool parseNormalMode(std::string_view text, NormalMode* mode);

struct NormalField {
    // Shared per-vertex channel: the historical Newell average in smooth and
    // hard-edge mode, the face-area weighted average in face-weighted mode.
    // Always sized to the vertex list so callers that only know per-vertex
    // normals (attribute transfer, fallbacks) keep working.
    std::vector<AutoRemesher::Vector3> vertexNormals;
    // Hard-edge mode only: one entry per face corner, aligned with the face.
    // Empty in the other modes, which keeps their output byte-identical to the
    // pre-#100 behavior.
    std::vector<std::vector<AutoRemesher::Vector3>> faceCornerNormals;
    // Hard-edge and face-weighted mode: 1-based smoothing group per face
    // (connected regions across non-crease edges).  Empty in smooth mode.  The
    // group partition is independent of whether the vn channel is written, so
    // --no-normals still gives the OBJ writer its `s` lines.
    std::vector<int> faceSmoothingGroups;
    size_t smoothingGroupCount = 0;
    size_t hardEdgeCount = 0;
};

// Compute the shading normals of one finished mesh.  featureDegrees is the
// dihedral threshold (--feature-deg) above which an interior edge is a crease;
// a hard edge splits the corner normals and separates two smoothing groups.
NormalField computeNormalField(
    std::span<const AutoRemesher::Vector3> vertices,
    std::span<const std::vector<size_t>> faces,
    NormalMode mode,
    double featureDegrees);

// Explicit face-area weighted vertex normals: each incident face contributes
// its unit normal scaled by its area.  Planar polygons agree with the Newell
// average; the formula is kept separate so the mode is not an alias hidden in
// a conditional inside the historical function.
std::vector<AutoRemesher::Vector3> computeFaceWeightedVertexNormals(
    std::span<const AutoRemesher::Vector3> vertices,
    std::span<const std::vector<size_t>> faces);

} // namespace cli

#endif
