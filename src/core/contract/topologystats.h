/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#ifndef AUTO_REMESHER_TOPOLOGYSTATS_H
#define AUTO_REMESHER_TOPOLOGYSTATS_H
#include <AutoRemesher/Vector3>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

// Topology of a polygon soup, counted with shared-edge adjacency - the same
// convention tools/metrics/mesh_metrics.py uses, so the numbers a caller reads
// out of the CLI and out of the Python toolkit describe the same thing.
struct TopologyStats {
    size_t vertices = 0;
    size_t faces = 0;
    size_t triangles = 0;
    size_t quads = 0;
    size_t nonQuads = 0;
    size_t boundaryEdges = 0;
    size_t boundaryLoops = 0;
    size_t nonManifoldEdges = 0;
    size_t components = 0;
    size_t degenerateFaces = 0;

    // "Non-manifold" means two different things to two different tools: here it
    // is an edge used by more than two faces, while Blender's Non Manifold
    // select also picks up boundary edges. One number forces the consumer to
    // guess which convention it is looking at, and a report that quietly
    // disagrees with Blender by the boundary count is worse than no report, so
    // both halves are spelled out. nonManifoldEdges keeps its historical
    // meaning; edgesWithMoreThanTwoFaces is that same count under a name that
    // cannot be misread, and nonManifoldEdgesBlender is the Blender-side sum.
    size_t edgesWithMoreThanTwoFaces = 0;
    size_t nonManifoldEdgesBlender = 0;

    // One connected shell, in the terms the Euler characteristic is stated in.
    // E is deduplicated (an edge shared by two faces is one edge), F counts the
    // faces the file has (a quad is one face, not two triangles), and V counts a
    // pinch vertex once per fan: where two cones meet at a single point, the
    // point is one vertex on each side, otherwise the shared corner would cancel
    // the curvature of two tunnels against one vertex and the reported genus
    // would be off by one per pinch.
    struct GenusComponent {
        // Index into genusPerComponent, and the same number handles[] uses.
        // 0 is the shell with the most faces; ties go to the lower first face.
        size_t component = 0;
        // Internal identity of the shell: the lowest face index it owns.  Not
        // printed; it is what collectHandles() matches its own components on.
        size_t firstFace = 0;
        size_t vertices = 0;
        size_t edges = 0;
        size_t faces = 0;
        // V - E + F, kept signed: a tunnel makes it negative, and the sign is
        // the first thing a reader checks.
        long long chi = 0;
        size_t boundaryLoops = 0;
        // (2 - chi - b) / 2.  Half integers are possible on a mesh whose genus
        // is not defined (a Moebius strip has chi 0); they are reported as they
        // come out, and wellDefined says not to trust them.
        double genus = 0.0;
        bool wellDefined = false;
    };
    std::vector<GenusComponent> genusPerComponent;
    double genusTotal = 0.0;
    // Genus is only meaningful for a surface that is a manifold, orientable and
    // integrally Euler-characterised: an edge with more than two faces, a shell
    // whose faces cannot be consistently oriented, a half-integer genus, or a
    // boundary count the loop walk could not close all make this false.  The
    // numbers above are still filled in - a QC gate that reads them on a broken
    // mesh gets the estimate, not a hole where the field should be.
    bool genusWellDefined = false;

    // Directed-edge consumers cannot join faces that traverse an otherwise
    // manifold edge in the same direction. A parity conflict means the shell
    // cannot be made consistent by reversing individual faces.
    size_t inconsistentWindingEdges = 0;
    size_t nonOrientableComponents = 0;
};

// A closed loop that contributes one generator of the first homology group,
// located by its bounding box.  The box is approximate by construction: a
// homology basis is not unique, and a generator may wind around several tunnels
// or share its span with another one, so the box says "this loop lives here",
// not "this is tunnel number 3".
struct HandleGenerator {
    Vector3 min;
    Vector3 max;
    // Edges in the loop: a short generator is a local one, a long one wraps
    // around several handles and its box covers all of them.
    size_t loopEdges = 0;
};

struct HandleComponent {
    // Matches GenusComponent::firstFace, so a caller can pair the two lists.
    size_t firstFace = 0;
    size_t generatorCount = 0;
    // The shell's own bounding box: free, and the only thing a handle is
    // guaranteed to lie inside.
    Vector3 bboxMin;
    Vector3 bboxMax;
    // The shortest generators first, capped at the maxGenerators argument.
    std::vector<HandleGenerator> generators;
    bool truncated = false;
};

// Locate handles by a tree-cotree decomposition: a spanning tree of the vertex
// graph, a spanning tree of the dual graph, and every edge in neither is one
// generator.  On a closed orientable shell there are exactly 2*genus of them,
// which is also the cheapest independent confirmation of the Euler count the
// report already states.  Cost is linear: two BFS passes and one short tree walk
// per generator.  Only called when --report-handles is given.
[[nodiscard]] std::vector<HandleComponent> collectHandles(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, size_t maxGenerators = 128);

struct HandleLoopComponent {
    // Matches HandleComponent::firstFace.
    size_t firstFace = 0;
    std::vector<std::vector<size_t>> loops;
};

// Same capped basis as collectHandles. Each loop lists consecutive mesh vertices,
// with the last joined back to the first. The basis interpretation assumes a
// closed orientable manifold shell. These paths are not validated cuts.
[[nodiscard]] std::vector<HandleLoopComponent> collectHandleLoops(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, size_t maxGenerators = 128);

// Count a polygon soup as it is: a repeated index or a zero-area face is counted
// and still contributes its edges, because an input check has to describe the
// file, not the file it should have been.
[[nodiscard]] TopologyStats analyzeTopology(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces);

// A quantile triple over a set of measured values, kept as plain doubles rather
// than a sorted vector so the struct stays copyable and cheap to put in a JSON
// report.  The quantiles are order statistics (an actual value from the mesh, no
// interpolation), because these numbers are compared against another tool's
// percentiles and an interpolated value is harder to explain than a coarse rank.
struct QualityRange {
    double min = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double max = 0.0;
};

// One high-valence vertex, with the numbers needed to tell "the input was
// already shredded there" from "the extraction folded a fan".  A valence of 54
// on a quad grid is not a pole a reviewer can fix by hand, it is a symptom, and a
// count alone does not say where it is: the position answers "which part of the
// model", the incident edge range answers "is it a sliver", and the face index
// makes the vertex addressable in the exported OBJ.
struct ValenceOutlier {
    // Index into the vertex array the stats were collected from: the same order
    // the OBJ writer emits, so v(vertex + 1) addresses it in the file.
    size_t vertex = 0;
    size_t valence = 0;
    Vector3 position;
    // Shortest and longest edge incident to the vertex.  A ratio far from 1 next
    // to a high valence is the sliver/spike pattern: many faces meeting along an
    // edge that collapsed.
    double minEdge = 0.0;
    double maxEdge = 0.0;
    // One face that uses the vertex, so a viewer can select it without a search.
    size_t face = 0;
    // cos of the smallest angle between the normals of two faces around the
    // vertex: 1 means flat, -1 means the fan folds back on itself.
    double minFaceCosine = 1.0;
};

// Quality of a quad mesh in the terms a retopology reviewer uses: how many
// unexpected poles sit away from the border, how uniform the edge lengths are,
// and how far a quad is from a square.  None of this is topology - it needs the
// vertex positions - which is why it is a separate struct: analyzeTopology has
// to stay cheap and position-free for the input checks that run before any
// geometry is trusted.
struct QualityStats {
    // Interior means "the faces around this vertex close up". A vertex no face
    // touches has no valence at all, so it is not a surface vertex and is not
    // counted here; a stray point would otherwise be reported as a valence-0
    // pole, i.e. as a defect the surface does not have.
    size_t interiorVertices = 0;
    // Interior vertices whose valence is not 4. Boundary vertices are excluded
    // by construction: their valence is low by design and counting them would
    // make every open model look full of poles.
    size_t poleCount = 0;
    double polesPct = 0.0;
    // Over all vertices, boundary included, so a bad fan at the border is not
    // hidden.
    size_t valenceMax = 0;
    // Histogram over interior vertices only. A vertex with valence below 3
    // cannot be interior on a real shell, so it lands in poleCount but in no
    // bucket rather than being silently reported as >5.
    size_t valence3 = 0;
    size_t valence4 = 0;
    size_t valence5 = 0;
    size_t valenceGt5 = 0;
    // Model units, one sample per unique edge (a half-edge walk would count
    // every interior edge twice and skew nothing but is wasted work).
    QualityRange edgeLength;
    // max edge / min edge over the four sides of each quad. Triangles and n-gons
    // are left out: the ratio of a degenerate polygon has no meaning to compare
    // across tools.
    QualityRange quadAspect;
    // max_edge^2 / (4 * area) for quads. Blender's own aspect is area-relative,
    // the plain side ratio is not, so both are reported instead of arguing about
    // which one is "the" aspect.
    double quadAspectAreaMax = 0.0;
    size_t zeroLengthEdges = 0;
    size_t degenerateFaces = 0;
    // Vertices with a valence above the outlier threshold, and the worst of them.
    // The threshold is a plain 6 because that is the first valence a quad grid
    // cannot produce without a defect nearby; "many" is whatever the histogram
    // above says, and this pair answers "where" and "how bad".
    size_t valenceOutlierThreshold = 6;
    size_t valenceOutlierCount = 0;
    std::vector<ValenceOutlier> valenceOutliers;
};

// bboxDiagonal is the bounding box diagonal of the mesh in model units - the
// only scale the caller knows.  Every relative threshold is derived from it so
// the same file measured in mm and in m agrees on what counts as degenerate.
// A non-positive diagonal falls back to absolute epsilons.
[[nodiscard]] QualityStats collectQuality(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces, double bboxDiagonal);

}

#endif
