/*
 * AutoRemesher headless CLI - engine collision proxy export (#106).
 *
 * A visual low-poly and a collision body are two different deliverables from the
 * same remesh: the first is what the player sees, the second is what the physics
 * engine pushes around.  Every game/robotics consumer builds the second by hand
 * today (Unreal's UCX_<name> body, or a convex hull sidecar), so the run that
 * already has the islands in hand builds it too.
 *
 * Two modes, and the difference is a guarantee rather than a quality level:
 *   hull        the convex hull of each island.  Always closed and always contains
 *               the island, which is what stops a character clipping through the
 *               floor; typically 40-200 triangles for a 20k-quad character.
 *   simplified  the island itself simplified by meshoptimizer down to
 *               --collision-target-faces, then expanded outwards until every island
 *               vertex is inside.  Keeps concavities (a hull fills the gap between
 *               an arm and the torso), at the price of a looser triangle count and
 *               an expansion step whose residual is reported.
 */
#ifndef AUTO_REMESHER_CLI_COLLISION_H
#define AUTO_REMESHER_CLI_COLLISION_H

#include "cli_json.h"

#include <AutoRemesher/Vector3>
#include <core/geom/subdlimit.h>

#include <cstddef>
#include <string>
#include <vector>

namespace cli {

enum class CollisionMode {
    None = 0,
    Hull = 1,
    Simplified = 2,
};

// One island's proxy, in the output mesh's own coordinate space (so --pivot /
// --normalize-scale, which the CLI applies to the written mesh, are already in it).
struct CollisionProxyMesh {
    std::size_t island = 0;
    std::vector<AutoRemesher::Vector3> vertices;
    std::vector<std::vector<std::size_t>> triangles;
    bool watertight = false;
    double volume = 0.0;
    std::size_t sourceFaces = 0;
    std::size_t outsidePoints = 0;
    double maximumOutside = 0.0;
};

struct CollisionBuild {
    std::vector<CollisionProxyMesh> proxies;
    std::string mode = "none";
    // Island counts and the summed numbers, ready for the result block.
    std::size_t islands = 0;
    std::size_t failedIslands = 0;
    std::size_t sourceFaces = 0;
    std::size_t proxyFaces = 0;
    std::size_t proxyVertices = 0;
    std::size_t watertightIslands = 0;
    std::size_t checkedPoints = 0;
    std::size_t outsidePoints = 0;
    double maximumOutside = 0.0;
    // The face budget the simplified mode aimed at (0 when the mode ignores it).
    std::size_t targetFaces = 0;
    double largestFaceRatio = 0.0;
};

// Split the finished quad mesh into connected components (islands) and build one
// proxy per island.  Degenerate islands (a plane, fewer than four corners) are
// counted in failedIslands and skipped rather than written as a broken body.
CollisionBuild buildCollisionProxies(const std::vector<AutoRemesher::Vector3>& vertices,
    const std::vector<std::vector<std::size_t>>& faces,
    CollisionMode mode,
    std::size_t targetFaces);

// <output stem>_collision.obj: every proxy as one object, named
// UCX_<prefix>_<island> so an Unreal import picks it up as a collision body.
std::string collisionSidecarPath(const std::string& outputPath);

bool writeCollisionSidecar(const std::string& path,
    const CollisionBuild& build,
    const std::string& namePrefix,
    std::string* error);

// The "collision" block of the result event: always emitted, with mode "none" and
// zeroed counts when the export was not asked for, so a caller can read the block
// unconditionally.
JsonValue collisionJson(const CollisionBuild& build);

// <output stem>.crease: the edges the SubD fit pinned, in the format Blender's
// "Subdivision Surface" crease import and OpenSubdiv's crease reader take
// (`e <a> <b> <weight>`, 0-based, weight 1 for a feature edge, 0.5 for a border).
// Written only when the fit ran, because that is the only run whose geometry was
// chosen around the crease set; a DCC that subdivides the cage without them gets a
// different surface than the fit was measured on, and the sidecar is how the caller
// finds out instead of guessing.
bool writeCreaseSidecar(const std::string& path,
    const std::vector<AutoRemesher::SubdCreaseEdge>& edges,
    std::string* error);

std::string creaseSidecarPath(const std::string& outputPath);

}

#endif
