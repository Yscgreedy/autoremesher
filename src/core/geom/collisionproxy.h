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
#ifndef AUTO_REMESHER_COLLISIONPROXY_H
#define AUTO_REMESHER_COLLISIONPROXY_H

#include <AutoRemesher/Vector3>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

// Convex hull of a point set, for the collision proxy a game engine wants next to
// the visual mesh (#106).  Deliberately not a mesh decimator: a UCX_ collision body
// is a convex hull, and a hull is the only construction that both reduces a 20k-quad
// character to a few dozen triangles *and* provably contains the geometry, which is
// the property "the character cannot clip through the floor" rests on.
//
// Incremental (gift-wrapping in the Clarkson-Shor sense): start from a tetrahedron
// of four extreme points, then for every remaining point either discard it as
// inside or replace the faces it sees with a fan from its horizon.  Every horizon
// edge gets exactly one new triangle, so the result is closed by construction; the
// edge count is verified anyway (watertight) and reported, because a silently
// non-closed hull is a collision body that leaks.
struct ConvexHullResult {
    // Hull corners only, in an order of their own; triangles index into this.
    std::vector<Vector3> vertices;
    std::vector<std::vector<std::size_t>> triangles;
    // Every edge borders exactly two triangles.  False means the construction hit
    // a numerical corner and the caller must not use the result.
    bool watertight = false;
    // Points that ended up inside (or on) the hull: the reduction the proxy buys.
    std::size_t discardedPoints = 0;
};

// Returns false - and leaves `hull` empty - for a degenerate input: fewer than four
// distinct vertices, all points collinear, or all points coplanar.  A caller that
// gets false must skip the island instead of writing a broken collision body.
bool buildConvexHull(const std::vector<Vector3>& points, ConvexHullResult* hull);

// The hull of a meshed island, which is what the export asks for: every position of
// the island is a candidate corner, and the faces are not used.  Same failure modes
// as buildConvexHull().
bool buildCollisionHull(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<std::size_t>>& faces,
    ConvexHullResult* hull);

// Signed volume of a closed triangle mesh, positive for outward-facing winding.
// The proxy report quotes it as the "this hull encloses something" sanity number.
double collisionProxyVolume(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<std::size_t>>& triangles);

// Every edge borders exactly two triangles.  A simplified body keeps the property
// only if the input was closed and the simplifier was not allowed to open it, so the
// report measures it instead of assuming it.
bool isWatertightMesh(const std::vector<std::vector<std::size_t>>& triangles);

// How many of `points` lie outside the closed triangle mesh, and the worst
// penetration depth.  O(points * triangles) on purpose: the proxies are small by
// design (tens to a few hundred triangles), and a full BVH here would be the
// expensive half of a feature that exists to be cheap.
std::size_t countPointsOutside(const std::vector<Vector3>& points,
    const std::vector<Vector3>& proxyVertices,
    const std::vector<std::vector<std::size_t>>& proxyTriangles,
    double tolerance,
    double* outMaximumDistance = nullptr);

}

#endif
