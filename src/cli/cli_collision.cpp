/*
 * AutoRemesher headless CLI - engine collision proxy export (#106).
 */
#include "cli_collision.h"

#include <core/geom/collisionproxy.h>

#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <numeric>
#include <sstream>

namespace cli {

namespace {

    using AutoRemesher::Vector3;

    // Union-find over faces: two faces are in the same island when they share a
    // vertex.  The pipeline's own island split describes the *input*; what a proxy
    // has to match is the delivered mesh, which the mirror and the weld may have
    // joined or cut since.
    std::vector<std::size_t> faceIslandIds(const std::vector<std::vector<std::size_t>>& faces,
        std::size_t vertexCount,
        std::size_t* islandCount)
    {
        std::vector<std::size_t> parent(faces.size());
        std::iota(parent.begin(), parent.end(), 0);
        const auto find = [&parent](std::size_t index) {
            while (parent[index] != index) {
                parent[index] = parent[parent[index]];
                index = parent[index];
            }
            return index;
        };
        const auto unite = [&parent, &find](std::size_t a, std::size_t b) {
            const std::size_t rootA = find(a);
            const std::size_t rootB = find(b);
            if (rootA != rootB)
                parent[std::max(rootA, rootB)] = std::min(rootA, rootB);
        };

        std::vector<std::size_t> firstFaceOfVertex(vertexCount, std::numeric_limits<std::size_t>::max());
        for (std::size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            for (const std::size_t vertex : faces[faceIndex]) {
                if (vertex >= vertexCount)
                    continue;
                if (std::numeric_limits<std::size_t>::max() == firstFaceOfVertex[vertex])
                    firstFaceOfVertex[vertex] = faceIndex;
                else
                    unite(firstFaceOfVertex[vertex], faceIndex);
            }
        }

        std::vector<std::size_t> ids(faces.size(), 0);
        std::vector<std::size_t> rootToIsland(faces.size(), std::numeric_limits<std::size_t>::max());
        std::size_t count = 0;
        for (std::size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            const std::size_t root = find(faceIndex);
            if (std::numeric_limits<std::size_t>::max() == rootToIsland[root]) {
                rootToIsland[root] = count;
                ++count;
            }
            ids[faceIndex] = rootToIsland[root];
        }
        if (islandCount)
            *islandCount = count;
        return ids;
    }

    // Closest place on a triangle, the same branch structure deviation.cpp uses.
    // Duplicated here on purpose: that one is internal to the geom module, and a
    // collision body is worth less than a second copy of 40 lines of Voronoi test.
    Vector3 closestOnTriangle(const Vector3& point, const Vector3& a, const Vector3& b, const Vector3& c)
    {
        const Vector3 ab = b - a;
        const Vector3 ac = c - a;
        const Vector3 ap = point - a;
        const double d1 = Vector3::dotProduct(ab, ap);
        const double d2 = Vector3::dotProduct(ac, ap);
        if (d1 <= 0.0 && d2 <= 0.0)
            return a;
        const Vector3 bp = point - b;
        const double d3 = Vector3::dotProduct(ab, bp);
        const double d4 = Vector3::dotProduct(ac, bp);
        if (d3 >= 0.0 && d4 <= d3)
            return b;
        const double vc = d1 * d4 - d3 * d2;
        if (vc <= 0.0 && d1 >= 0.0 && d3 <= 0.0) {
            const double denom = d1 - d3;
            return a + ab * ((denom != 0.0) ? d1 / denom : 0.0);
        }
        const Vector3 cp = point - c;
        const double d5 = Vector3::dotProduct(ab, cp);
        const double d6 = Vector3::dotProduct(ac, cp);
        if (d6 >= 0.0 && d5 <= d6)
            return c;
        const double vb = d5 * d2 - d1 * d6;
        if (vb <= 0.0 && d2 >= 0.0 && d6 <= 0.0) {
            const double denom = d2 - d6;
            return a + ac * ((denom != 0.0) ? d2 / denom : 0.0);
        }
        const double va = d3 * d6 - d5 * d4;
        if (va <= 0.0 && (d4 - d3) >= 0.0 && (d5 - d6) >= 0.0) {
            const double denom = (d4 - d3) + (d5 - d6);
            return b + (c - b) * ((denom != 0.0) ? (d4 - d3) / denom : 0.0);
        }
        const double denom = va + vb + vc;
        if (!(std::fabs(denom) > 0.0))
            return a;
        return a + ab * (vb / denom) + ac * (vc / denom);
    }

    // meshoptimizer simplification of one island to `targetFaces` triangles.
    bool simplifyIsland(const std::vector<Vector3>& islandVertices,
        const std::vector<std::vector<std::size_t>>& islandTriangles,
        std::size_t targetFaces,
        std::vector<Vector3>* outVertices,
        std::vector<std::vector<std::size_t>>* outTriangles)
    {
        if (islandTriangles.empty() || islandVertices.size() < 4)
            return false;

        std::vector<unsigned int> indices;
        indices.reserve(islandTriangles.size() * 3);
        for (const auto& triangle : islandTriangles) {
            for (const std::size_t vertex : triangle)
                indices.push_back(static_cast<unsigned int>(vertex));
        }

        // Float positions centred on the island: meshoptimizer's error metric is
        // relative to the extents, and a mesh sitting 1000 units from the origin
        // would lose precision to the centring anyway.
        Vector3 centre;
        for (const Vector3& vertex : islandVertices)
            centre += vertex;
        centre = centre * (1.0 / static_cast<double>(islandVertices.size()));
        std::vector<float> positions;
        positions.reserve(islandVertices.size() * 3);
        for (const Vector3& vertex : islandVertices) {
            const Vector3 local = vertex - centre;
            positions.push_back(static_cast<float>(local.x()));
            positions.push_back(static_cast<float>(local.y()));
            positions.push_back(static_cast<float>(local.z()));
        }

        // Lock the border: an island with an open border must not have that border
        // simplified away, or the proxy gains a hole a physics engine falls through.
        std::vector<unsigned int> remap(islandVertices.size());
        const std::size_t weldedCount = meshopt_generateVertexRemap(remap.data(),
            indices.data(), indices.size(), positions.data(), islandVertices.size(), sizeof(float) * 3);
        std::vector<unsigned int> weldedIndices = indices;
        meshopt_remapIndexBuffer(weldedIndices.data(), indices.data(), indices.size(), remap.data());
        std::vector<float> weldedPositions(weldedCount * 3);
        meshopt_remapVertexBuffer(weldedPositions.data(), positions.data(), islandVertices.size(), sizeof(float) * 3, remap.data());

        std::vector<unsigned int> simplified(weldedIndices.size());
        const std::size_t targetIndexCount = std::max<std::size_t>(12, targetFaces) * 3;
        float resultError = 0.0f;
        const std::size_t produced = meshopt_simplify(simplified.data(),
            weldedIndices.data(), weldedIndices.size(),
            weldedPositions.data(), weldedCount, sizeof(float) * 3,
            std::min(targetIndexCount, weldedIndices.size()), 1.0f,
            meshopt_SimplifyLockBorder, &resultError);
        simplified.resize(produced);
        if (simplified.size() < 12)
            return false;

        // The simplifier keeps the original vertex buffer; compact to what survived.
        outVertices->clear();
        outTriangles->clear();
        std::vector<std::size_t> outputIndexOfWelded(weldedCount, std::numeric_limits<std::size_t>::max());
        for (std::size_t index = 0; index + 2 < simplified.size(); index += 3) {
            std::vector<std::size_t> triangle(3);
            for (std::size_t corner = 0; corner < 3; ++corner) {
                const unsigned int weldedIndex = simplified[index + corner];
                if (weldedIndex >= weldedCount)
                    return false;
                if (std::numeric_limits<std::size_t>::max() == outputIndexOfWelded[weldedIndex]) {
                    outputIndexOfWelded[weldedIndex] = outVertices->size();
                    outVertices->push_back(Vector3(weldedPositions[weldedIndex * 3] + centre.x(),
                        weldedPositions[weldedIndex * 3 + 1] + centre.y(),
                        weldedPositions[weldedIndex * 3 + 2] + centre.z()));
                }
                triangle[corner] = outputIndexOfWelded[weldedIndex];
            }
            outTriangles->push_back(triangle);
        }
        return outTriangles->size() >= 4;
    }

    std::vector<Vector3> proxyVertexNormals(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<std::size_t>>& triangles)
    {
        std::vector<Vector3> normals(vertices.size());
        for (const auto& triangle : triangles) {
            if (triangle.size() != 3)
                continue;
            const Vector3 normal = Vector3::crossProduct(vertices[triangle[1]] - vertices[triangle[0]],
                vertices[triangle[2]] - vertices[triangle[0]]);
            for (const std::size_t vertex : triangle)
                normals[vertex] += normal;
        }
        for (Vector3& normal : normals) {
            const double length = normal.length();
            normal = length > 1e-20 ? normal * (1.0 / length) : Vector3();
        }
        return normals;
    }

    double boundingDiagonalOf(const std::vector<Vector3>& points)
    {
        if (points.empty())
            return 0.0;
        Vector3 minimum = points.front();
        Vector3 maximum = minimum;
        for (const Vector3& point : points) {
            for (int axis = 0; axis < 3; ++axis) {
                minimum[axis] = std::min(minimum[axis], point[axis]);
                maximum[axis] = std::max(maximum[axis], point[axis]);
            }
        }
        return (maximum - minimum).length();
    }

    // Farthest-point sampling: the first corner is the one furthest from the
    // centroid, every next one is the point furthest from everything chosen so far.
    // A uniform stride would pick by index and miss the extremes (an index order
    // says nothing about where a vertex is); FPS spreads the corners over the whole
    // island, which is what keeps the hull's inflation - the price of dropping the
    // other corners - small.
    std::vector<Vector3> stratifiedSubset(const std::vector<Vector3>& points, std::size_t targetCount)
    {
        if (points.size() <= targetCount)
            return points;

        Vector3 centre;
        for (const Vector3& point : points)
            centre += point;
        centre = centre * (1.0 / static_cast<double>(points.size()));

        std::vector<Vector3> chosen;
        chosen.reserve(targetCount);
        std::size_t first = 0;
        double bestDistanceSq = -1.0;
        for (std::size_t index = 0; index < points.size(); ++index) {
            const double distanceSq = (points[index] - centre).lengthSquared();
            if (distanceSq > bestDistanceSq) {
                bestDistanceSq = distanceSq;
                first = index;
            }
        }
        chosen.push_back(points[first]);

        // Distance to the nearest chosen corner, updated as corners are added: the
        // cost stays O(points * targetCount) instead of O(points^2).
        std::vector<double> nearestSq(points.size(), std::numeric_limits<double>::max());
        while (chosen.size() < targetCount) {
            const Vector3& last = chosen.back();
            std::size_t next = 0;
            double worst = -1.0;
            for (std::size_t index = 0; index < points.size(); ++index) {
                nearestSq[index] = std::min(nearestSq[index], (points[index] - last).lengthSquared());
                if (nearestSq[index] > worst) {
                    worst = nearestSq[index];
                    next = index;
                }
            }
            if (!(worst > 0.0))
                break;
            chosen.push_back(points[next]);
        }
        return chosen;
    }

    // How far `point` is in front of `hull`, i.e. how far outside it is; <= 0 means
    // inside (a hull is convex, so "in front of one face" is exactly "outside").
    double frontOfHull(const AutoRemesher::ConvexHullResult& hull, const Vector3& point)
    {
        double worst = -std::numeric_limits<double>::max();
        for (const auto& triangle : hull.triangles) {
            if (triangle.size() != 3)
                continue;
            const Vector3& a = hull.vertices[triangle[0]];
            Vector3 normal = Vector3::crossProduct(hull.vertices[triangle[1]] - a,
                hull.vertices[triangle[2]] - a);
            const double length = normal.length();
            if (!(length > 1e-20))
                continue;
            normal = normal * (1.0 / length);
            worst = std::max(worst, Vector3::dotProduct(normal, point - a));
        }
        return worst;
    }

    // Grow the corner set until the hull contains the island, or until the face
    // budget is spent.  This is a lazy convex hull: each round adds the single
    // furthest-violating point and re-hulls, which converges to the exact hull in a
    // number of rounds proportional to how badly the first sampling missed - and on
    // an object whose hull is cheap (a crate, a prop, a convex limb) it reaches
    // containment with no inflation at all.  Only when the budget stops the growth
    // (a sphere: its exact hull has ~1800 triangles) does the caller inflate, and
    // the report says how many vertices are still outside.
    bool growHullToContain(const std::vector<Vector3>& points,
        std::vector<Vector3> corners,
        std::size_t faceCap,
        double tolerance,
        AutoRemesher::ConvexHullResult* hull,
        bool* contained)
    {
        if (contained)
            *contained = false;
        bool built = false;
        for (int round = 0; round < 96; ++round) {
            if (!AutoRemesher::buildConvexHull(corners, hull))
                return false;
            built = true;
            if (hull->triangles.size() > faceCap)
                return true;
            double worst = -std::numeric_limits<double>::max();
            std::size_t worstIndex = 0;
            for (std::size_t index = 0; index < points.size(); ++index) {
                const double front = frontOfHull(*hull, points[index]);
                if (front > worst) {
                    worst = front;
                    worstIndex = index;
                }
            }
            if (!(worst > tolerance)) {
                if (contained)
                    *contained = true;
                return true;
            }
            corners.push_back(points[worstIndex]);
        }
        return built;
    }

    // Push a proxy outwards until the island it stands in for is inside it.
    //
    // Per island vertex: find the closest place on the proxy and the outward distance
    // it is in front of that face; the face's three vertices then move out along
    // their (averaged) normals by the worst such distance.  A vertex's normal is not
    // an exact offset of the polyhedron - the faces tilt - so one pass leaves a
    // residual and the loop re-measures; the safety factor makes each pass overshoot
    // slightly, which is the cheap way to close the last few thousandths of a percent
    // instead of iterating to a fixed point that a tilting vertex may never reach.
    // The caller reports what is still outside, so a body that could not be closed
    // says so rather than claiming a guarantee it does not have.
    void dilateToContain(std::vector<Vector3>* proxyVertices,
        const std::vector<std::vector<std::size_t>>& proxyTriangles,
        const std::vector<Vector3>& islandVertices,
        double tolerance)
    {
        if (proxyVertices->empty() || proxyTriangles.empty() || islandVertices.empty())
            return;
        constexpr double safety = 1.5;
        for (int pass = 0; pass < 10; ++pass) {
            const std::vector<Vector3> normals = proxyVertexNormals(*proxyVertices, proxyTriangles);
            std::vector<double> offsets(proxyVertices->size(), 0.0);
            for (const Vector3& point : islandVertices) {
                double bestDistanceSq = std::numeric_limits<double>::max();
                std::size_t bestTriangle = proxyTriangles.size();
                Vector3 bestClosest;
                for (std::size_t triangleIndex = 0; triangleIndex < proxyTriangles.size(); ++triangleIndex) {
                    const auto& triangle = proxyTriangles[triangleIndex];
                    if (triangle.size() != 3)
                        continue;
                    const Vector3 closest = closestOnTriangle(point,
                        (*proxyVertices)[triangle[0]], (*proxyVertices)[triangle[1]], (*proxyVertices)[triangle[2]]);
                    const double distanceSq = (point - closest).lengthSquared();
                    if (distanceSq < bestDistanceSq) {
                        bestDistanceSq = distanceSq;
                        bestTriangle = triangleIndex;
                        bestClosest = closest;
                    }
                }
                if (bestTriangle >= proxyTriangles.size())
                    continue;
                const auto& triangle = proxyTriangles[bestTriangle];
                Vector3 normal = Vector3::crossProduct((*proxyVertices)[triangle[1]] - (*proxyVertices)[triangle[0]],
                    (*proxyVertices)[triangle[2]] - (*proxyVertices)[triangle[0]]);
                const double length = normal.length();
                if (!(length > 1e-20))
                    continue;
                normal = normal * (1.0 / length);
                const double forward = Vector3::dotProduct(normal, point - bestClosest);
                if (!(forward > tolerance))
                    continue;
                for (const std::size_t corner : triangle)
                    offsets[corner] = std::max(offsets[corner], forward * safety + tolerance);
            }
            bool moved = false;
            for (std::size_t vertexIndex = 0; vertexIndex < proxyVertices->size(); ++vertexIndex) {
                if (!(offsets[vertexIndex] > 0.0))
                    continue;
                // A vertex whose incident faces cancel (a saddle or a degenerate pair)
                // has no normal to move along; leave it and let the containment check
                // report it.
                if (normals[vertexIndex].isZero())
                    continue;
                (*proxyVertices)[vertexIndex] += normals[vertexIndex] * offsets[vertexIndex];
                moved = true;
            }
            if (!moved)
                break;
        }
    }
}

bool writeCollisionSidecar(const std::string& path,
    const CollisionBuild& build,
    const std::string& namePrefix,
    std::string* error)
{
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        if (error)
            *error = "cannot write " + path;
        return false;
    }
    file << "# AutoRemesher collision proxy (" << build.mode << "), one body per island.\n"
         << "# Object names follow the UCX_<mesh>_<island> convention an Unreal import\n"
         << "# turns into a convex collision body; a plain importer sees triangles.\n";
    file.setf(std::ios::fixed);
    file << std::setprecision(9);
    std::size_t vertexOffset = 0;
    for (const CollisionProxyMesh& proxy : build.proxies) {
        const std::string name = "UCX_" + namePrefix + "_" + std::to_string(proxy.island);
        file << "o " << name << "\n";
        for (const Vector3& vertex : proxy.vertices)
            file << "v " << vertex.x() << ' ' << vertex.y() << ' ' << vertex.z() << '\n';
        file << "g " << name << "\n";
        for (const auto& triangle : proxy.triangles) {
            if (triangle.size() != 3)
                continue;
            file << "f " << (triangle[0] + vertexOffset + 1) << ' ' << (triangle[1] + vertexOffset + 1) << ' '
                 << (triangle[2] + vertexOffset + 1) << '\n';
        }
        vertexOffset += proxy.vertices.size();
    }
    file.flush();
    if (!file) {
        if (error)
            *error = "write failed: " + path;
        return false;
    }
    return true;
}

std::string collisionSidecarPath(const std::string& outputPath)
{
    return std::filesystem::path(outputPath).replace_extension().string() + "_collision.obj";
}

std::string creaseSidecarPath(const std::string& outputPath)
{
    return std::filesystem::path(outputPath).replace_extension().string() + ".crease";
}

bool writeCreaseSidecar(const std::string& path,
    const std::vector<AutoRemesher::SubdCreaseEdge>& edges,
    std::string* error)
{
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        if (error)
            *error = "cannot write " + path;
        return false;
    }
    // The first block is a comment for a human; the `e` lines are the data.  A
    // border edge gets weight 0.5: it is not a modelled crease, it is the opening
    // the mesh already had, and the two must not be confused on re-import.
    file << "# AutoRemesher SubD crease set: edges the limit fit pinned.\n"
         << "# e <vertex a> <vertex b> <weight>  (0-based; 1 = feature edge, 0.5 = open border)\n";
    for (const AutoRemesher::SubdCreaseEdge& edge : edges) {
        file << "e " << edge.a << ' ' << edge.b << ' ' << (edge.boundary ? 0.5 : 1.0) << "\n";
    }
    file.flush();
    if (!file) {
        if (error)
            *error = "write failed: " + path;
        return false;
    }
    return true;
}

JsonValue collisionJson(const CollisionBuild& build)
{
    JsonValue out = JsonValue::makeObject();
    out.set("mode", JsonValue::makeString(build.mode));
    out.set("islands", JsonValue::makeUInt(build.islands));
    out.set("failed_islands", JsonValue::makeUInt(build.failedIslands));
    out.set("source_faces", JsonValue::makeUInt(build.sourceFaces));
    out.set("proxy_faces", JsonValue::makeUInt(build.proxyFaces));
    out.set("proxy_vertices", JsonValue::makeUInt(build.proxyVertices));
    out.set("watertight_islands", JsonValue::makeUInt(build.watertightIslands));
    out.set("checked_points", JsonValue::makeUInt(build.checkedPoints));
    out.set("outside_points", JsonValue::makeUInt(build.outsidePoints));
    out.set("max_outside", JsonValue::makeFixed(build.maximumOutside, 9));
    out.set("largest_face_ratio", JsonValue::makeFixed(build.largestFaceRatio, 6));
    out.set("target_faces", JsonValue::makeUInt(build.targetFaces));
    return out;
}

CollisionBuild buildCollisionProxies(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<std::size_t>>& faces,
    CollisionMode mode,
    std::size_t targetFaces)
{
    CollisionBuild build;
    build.mode = mode == CollisionMode::Hull ? "hull" : (mode == CollisionMode::Simplified ? "simplified" : "none");
    if (mode == CollisionMode::None || vertices.empty() || faces.empty())
        return build;

    std::size_t islandCount = 0;
    const std::vector<std::size_t> islandIds = faceIslandIds(faces, vertices.size(), &islandCount);
    build.islands = islandCount;
    build.targetFaces = mode == CollisionMode::Simplified ? targetFaces : 0;

    // Per island: the vertex set (every position, so the hull sees the whole
    // surface) and, for the simplified mode, the triangulated faces.  One shared
    // local-index array is enough because islands are disjoint in vertices by
    // construction - an islands x vertices table would be the whole mesh copied once
    // per island, which on a 100-island scene is the memory the export does not have.
    std::vector<std::vector<Vector3>> islandVertices(islandCount);
    std::vector<std::vector<std::vector<std::size_t>>> islandTriangles(islandCount);
    std::vector<std::size_t> localIndex(vertices.size(), std::numeric_limits<std::size_t>::max());
    for (std::size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
        const std::size_t island = islandIds[faceIndex];
        const auto& face = faces[faceIndex];
        for (const std::size_t vertex : face) {
            if (vertex >= vertices.size())
                continue;
            if (std::numeric_limits<std::size_t>::max() == localIndex[vertex]) {
                localIndex[vertex] = islandVertices[island].size();
                islandVertices[island].push_back(vertices[vertex]);
            }
        }
        for (std::size_t corner = 1; corner + 1 < face.size(); ++corner) {
            std::vector<std::size_t> triangle(3);
            triangle[0] = localIndex[face[0]];
            triangle[1] = localIndex[face[corner]];
            triangle[2] = localIndex[face[corner + 1]];
            if (std::numeric_limits<std::size_t>::max() == triangle[0] || std::numeric_limits<std::size_t>::max() == triangle[1] || std::numeric_limits<std::size_t>::max() == triangle[2])
                continue;
            islandTriangles[island].push_back(triangle);
        }
        ++build.sourceFaces;
    }

    for (std::size_t island = 0; island < islandCount; ++island) {
        CollisionProxyMesh proxy;
        proxy.island = island;
        proxy.sourceFaces = islandTriangles[island].size();
        bool built = false;
        if (mode == CollisionMode::Hull) {
            // "Extremely low polygon" is the point of a collision body, and the exact
            // hull of a 2000-vertex sphere has ~1800 triangles - that is a second
            // visual mesh, not a collision proxy.  So the corners come from a
            // stratified subset (a convex body of S generic corners has ~2S faces)
            // and the body is then inflated until every dropped vertex is inside
            // again.  Containment is measured, not assumed: outsidePoints in the
            // report is the proof, and the warning above fires when it is non-zero.
            const std::size_t budget = targetFaces > 0
                ? std::max<std::size_t>(8, targetFaces)
                : 64;
            const std::size_t cornerTarget = std::max<std::size_t>(8, budget / 2);
            const double diagonal = boundingDiagonalOf(islandVertices[island]);
            // Against a collision body, being a thousandth of the diagonal inside is
            // not a leak - the body is inflated by that much on purpose so the
            // physics engine does not see gaps between coplanar input triangles.
            const double tolerance = 1e-3 * diagonal;
            AutoRemesher::ConvexHullResult hull;
            bool contained = false;
            if (growHullToContain(islandVertices[island],
                    stratifiedSubset(islandVertices[island], cornerTarget),
                    budget, tolerance, &hull, &contained)) {
                if (!contained) {
                    // The budget stopped the growth: push what is left outwards.  The
                    // body grows slightly larger than the island, which is the honest
                    // price of "64 triangles whatever the shape"; outsidePoints in the
                    // report says whether even that was enough.
                    dilateToContain(&hull.vertices, hull.triangles, islandVertices[island], tolerance);
                }
                proxy.vertices = std::move(hull.vertices);
                proxy.triangles = std::move(hull.triangles);
                proxy.watertight = hull.watertight;
                built = true;
            }
        } else {
            const std::size_t budget = targetFaces > 0
                ? targetFaces
                : std::clamp<std::size_t>(proxy.sourceFaces / 100, 12, 96);
            std::vector<Vector3> simplifiedVertices;
            std::vector<std::vector<std::size_t>> simplifiedTriangles;
            if (simplifyIsland(islandVertices[island], islandTriangles[island], budget,
                    &simplifiedVertices, &simplifiedTriangles)) {
                // Expand before measuring: the exported body is the dilated one, and
                // a number reported for the undilated mesh would be a number about a
                // file nobody gets.
                const double diagonal = boundingDiagonalOf(islandVertices[island]);
                dilateToContain(&simplifiedVertices, simplifiedTriangles, islandVertices[island], 1e-4 * diagonal);
                proxy.vertices = std::move(simplifiedVertices);
                proxy.triangles = std::move(simplifiedTriangles);
                built = true;
            }
        }

        if (!built) {
            ++build.failedIslands;
            continue;
        }

        proxy.volume = AutoRemesher::collisionProxyVolume(proxy.vertices, proxy.triangles);
        const double diagonal = boundingDiagonalOf(islandVertices[island]);
        double maximumOutside = 0.0;
        proxy.outsidePoints = AutoRemesher::countPointsOutside(islandVertices[island],
            proxy.vertices, proxy.triangles, 1e-3 * diagonal, &maximumOutside);
        proxy.maximumOutside = maximumOutside;

        build.checkedPoints += islandVertices[island].size();
        build.outsidePoints += proxy.outsidePoints;
        build.maximumOutside = std::max(build.maximumOutside, proxy.maximumOutside);
        build.proxyFaces += proxy.triangles.size();
        build.proxyVertices += proxy.vertices.size();
        // hull mode already proves it during construction; a simplified body is
        // measured, because the simplifier can open a border the input did not have.
        if (mode != CollisionMode::Hull)
            proxy.watertight = AutoRemesher::isWatertightMesh(proxy.triangles);
        if (proxy.watertight)
            ++build.watertightIslands;
        if (proxy.sourceFaces > 0) {
            build.largestFaceRatio = std::max(build.largestFaceRatio,
                static_cast<double>(proxy.triangles.size()) / static_cast<double>(proxy.sourceFaces));
        }
        build.proxies.push_back(std::move(proxy));
    }
    return build;
}

}
