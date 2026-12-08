/*
 * AutoRemesher headless CLI - optional position welding of an imported glTF scene.
 *
 * A glTF exporter splits one vertex into several whenever two corners disagree on
 * a UV, a normal or a material slot: PolyHaven's 1k sculptures come back at a
 * 1.12x-2.41x split ratio, and a closed statue then imports as 24-158 open
 * islands (issue #190).  The pipeline downstream treats every island as its own
 * shell, so a watertight solid never reaches the closed-input path and the hole
 * filler turns the seams into hundreds of boundary edges.
 *
 * This pass collapses vertices whose positions coincide within a tolerance taken
 * as a FRACTION of the bounding-box diagonal - a fixed 1e-5 silently welds a
 * millimetre-scale model into a handful of points - and rebuilds every
 * per-vertex channel the importer filled (positions, normals, COLOR_0,
 * TEXCOORD_1, skin influences, morph deltas, "_" attributes) against the merged
 * index.  The per-corner UV channel is untouched: it is indexed by face corner,
 * not by vertex, so a seam survives as the seam it is.
 *
 * It is opt-in on purpose.  Welding is destructive where the split was
 * intentional (a hard edge authored as two normals, a UV seam the caller wanted
 * kept), so the default run describes the file it was handed.
 */
#ifndef AUTO_REMESHER_CLI_MESH_WELD_H
#define AUTO_REMESHER_CLI_MESH_WELD_H

#include "cli_gltf_scene.h"

#include <cstddef>

namespace cli {

// What one weld pass did, in the terms a report says it in.
struct InputWeldStats {
    // 0 until a pass actually ran, which is what keeps the result block absent
    // from a run that did not ask for welding.
    size_t inputVertices = 0;
    size_t outputVertices = 0;
    size_t mergedVertices = 0;
    // Triangles dropped because two of their corners landed on one vertex; a
    // sliver has no area left after the weld and would only reach the extractor
    // as a degenerate face.
    size_t degenerateTrianglesDropped = 0;
    // Absolute tolerance the run used, in model units.
    double tolerance = 0.0;
    // Tolerance as the caller stated it: a fraction of the bbox diagonal.
    double toleranceFraction = 0.0;
};

// Weld scene->vertices in place when toleranceFraction is positive and the scene
// carried geometry.  Returns true when a pass ran, false when the request was a
// no-op (tolerance <= 0, fewer than two vertices) - the caller reports only the
// runs that happened.
bool weldSceneVertices(GltfScene* scene, double toleranceFraction, InputWeldStats* stats);

} // namespace cli

#endif
