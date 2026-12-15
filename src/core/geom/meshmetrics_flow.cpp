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

// The flow block of the metrics: ring closure, crease coverage, poles on
// features, false creases and edge flow.  Kept in its own translation unit so
// collectFlow() reads as the order the numbers are produced in.
//
// Every block keeps the loop it had, in the order it had it: the report fields
// are medians and percentages over these loops, so a traversal or accumulation
// order that moved would move a number in the equivalence gate without any
// visible logic change.  Each block therefore starts by aliasing the fields it
// reads out of the shared structures - the loops below are the original ones,
// unchanged, and should stay that way.
//
// What the blocks share is two structures, built once in collectFlow() and
// passed by reference rather than kept as globals: FlowReference (the output
// edge table plus the reference vertex normals and feature edges) and
// CurvatureField (the reference's curvature directions and the anisotropy
// threshold).  Both are file-local and never escape this translation unit.

#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/TopologyStats>
#include <algorithm>
#include <cmath>
#include <core/geom/meshmetrics_internal.h>
#include <cstdint>
#include <numbers>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AutoRemesher {

namespace {
    // The crease mask cannot resolve a dihedral narrower than 1 degree or wider than
    // 179.  Keeping the clamp in one place means the threshold that is applied and
    // the threshold the report echoes cannot drift apart.
    double clampFeatureDegrees(double value)
    {
        return std::clamp(value, 1.0, 179.0);
    }

    // What the blocks below measure against: the output edge table, how long its
    // mean edge is, and the reference surface reduced to the two things the numbers
    // need - an area weighted normal per reference vertex, and the feature edge
    // midpoints with their directions.  Built once and passed by reference, so no
    // block can disagree with another about what an edge is.
    struct FlowReference {
        detail::SoupTopology outputTopology;
        double meanEdgeLength = 0.0;
        std::vector<Vector3> vertexNormals;
        std::vector<Vector3> creaseMidpoints;
        std::vector<Vector3> creaseDirections;
    };

    // The crossed curvature field of the reference surface: a per-vertex minimum
    // direction, the anisotropy that says whether it is meaningful, and the two
    // scalars that decide which output edges are evaluated against it.
    struct CurvatureField {
        detail::PointGrid grid;
        std::vector<Vector3> minimumDirections;
        std::vector<double> anisotropy;
        double threshold = 0.0;
        double referenceDiagonal = 0.0;
    };

    // Ring closure: the block that needs no reference.  A quad contributes two
    // "steps" (its two pairs of opposite edges); two steps are in the same ring
    // when they share an edge, which is exactly "the loop continues through this
    // face".
    void collectRingStats(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces, FlowStats& stats)
    {
        std::vector<size_t> quadFaces;
        for (size_t faceIndex = 0; faceIndex < faces.size(); ++faceIndex) {
            if (4 == faces[faceIndex].size())
                quadFaces.push_back(faceIndex);
        }
        stats.quadFaces = quadFaces.size();
        // Boundary edges are counted over every output face, the same way
        // analyzeTopology defines topology.boundaryEdges: an edge used by one
        // face.  The ring pass below needs their keys to mark pierced rings.
        std::unordered_map<detail::EdgeKey, uint8_t, detail::EdgeKeyHash> edgeUses;
        size_t edgeSlots = 0;
        for (const std::vector<size_t>& face : faces)
            edgeSlots += face.size();
        edgeUses.reserve(edgeSlots);
        for (const std::vector<size_t>& face : faces) {
            if (face.size() < 3)
                continue;
            for (size_t i = 0; i < face.size(); ++i) {
                const size_t from = face[i];
                const size_t to = face[(i + 1) % face.size()];
                if (from == to || from >= vertices.size() || to >= vertices.size())
                    continue;
                uint8_t& uses = edgeUses[detail::makeEdgeKey(from, to)];
                if (uses < 2)
                    ++uses;
            }
        }
        std::vector<detail::EdgeKey> boundaryEdgeKeys;
        for (const auto& [key, uses] : edgeUses) {
            if (1 == uses)
                boundaryEdgeKeys.push_back(key);
        }
        stats.boundaryEdgeCount = boundaryEdgeKeys.size();
        if (!quadFaces.empty()) {
            // One step per pair of opposite edges.  Step (2 * quad + 0) owns the two
            // edges a ring crosses; step (2 * quad + 1) owns the other pair.  Two
            // steps are in the same ring when they share an edge, which is exactly
            // "the loop continues through this face".
            const size_t stepCount = quadFaces.size() * 2;
            detail::DisjointSets sets(stepCount);
            std::vector<size_t> sharedEdges(stepCount, 0);
            std::unordered_map<detail::EdgeKey, std::vector<size_t>, detail::EdgeKeyHash> edgeOwners;
            edgeOwners.reserve(stepCount * 2);
            for (size_t index = 0; index < quadFaces.size(); ++index) {
                const std::vector<size_t>& face = faces[quadFaces[index]];
                const detail::EdgeKey first = detail::makeEdgeKey(face[0], face[1]);
                const detail::EdgeKey second = detail::makeEdgeKey(face[1], face[2]);
                const detail::EdgeKey third = detail::makeEdgeKey(face[2], face[3]);
                const detail::EdgeKey fourth = detail::makeEdgeKey(face[3], face[0]);
                edgeOwners[first].push_back(index * 2 + 0);
                edgeOwners[third].push_back(index * 2 + 0);
                edgeOwners[second].push_back(index * 2 + 1);
                edgeOwners[fourth].push_back(index * 2 + 1);
            }
            for (const auto& [edgeKey, members] : edgeOwners) {
                (void)edgeKey;
                if (members.size() < 2)
                    continue;
                for (size_t position = 1; position < members.size(); ++position) {
                    sets.unite(members[0], members[position]);
                    ++sharedEdges[members[0]];
                    ++sharedEdges[members[position]];
                }
            }
            for (size_t step = 0; step < stepCount; ++step) {
                if (sharedEdges[step] < 2)
                    ++stats.openSteps;
            }

            std::unordered_map<size_t, std::vector<size_t>> rings;
            rings.reserve(stepCount);
            for (size_t step = 0; step < stepCount; ++step)
                rings[sets.find(step)].push_back(step);
            stats.ringComponents = rings.size();

            std::vector<uint8_t> faceInClosedRing(quadFaces.size(), 0);
            std::vector<uint8_t> faceInSpiralRing(quadFaces.size(), 0);
            // Lookup of the edges the ring steps own against the boundary set.
            // A boundary edge belongs to a single face, so it always lands on
            // exactly one step (the pair of opposite edges that contains it).
            std::unordered_map<detail::EdgeKey, bool, detail::EdgeKeyHash> boundaryEdges;
            boundaryEdges.reserve(boundaryEdgeKeys.size());
            for (const detail::EdgeKey& key : boundaryEdgeKeys)
                boundaryEdges.emplace(key, true);
            std::vector<uint8_t> stepTouchesBoundary(stepCount, 0);
            for (size_t index = 0; index < quadFaces.size(); ++index) {
                const std::vector<size_t>& face = faces[quadFaces[index]];
                const detail::EdgeKey first = detail::makeEdgeKey(face[0], face[1]);
                const detail::EdgeKey second = detail::makeEdgeKey(face[1], face[2]);
                const detail::EdgeKey third = detail::makeEdgeKey(face[2], face[3]);
                const detail::EdgeKey fourth = detail::makeEdgeKey(face[3], face[0]);
                if (boundaryEdges.find(first) != boundaryEdges.end()
                    || boundaryEdges.find(third) != boundaryEdges.end())
                    stepTouchesBoundary[index * 2 + 0] = 1;
                if (boundaryEdges.find(second) != boundaryEdges.end()
                    || boundaryEdges.find(fourth) != boundaryEdges.end())
                    stepTouchesBoundary[index * 2 + 1] = 1;
            }
            std::vector<double> ringLengths;
            ringLengths.reserve(rings.size());
            size_t piercedRings = 0;
            for (const auto& [ringRoot, members] : rings) {
                (void)ringRoot;
                ringLengths.push_back((double)members.size());
                for (size_t step : members) {
                    if (stepTouchesBoundary[step]) {
                        ++piercedRings;
                        break;
                    }
                }
                bool closed = true;
                for (size_t step : members) {
                    if (sharedEdges[step] < 2) {
                        closed = false;
                        break;
                    }
                }
                if (!closed)
                    continue;
                ++stats.closedRings;
                for (size_t step : members)
                    faceInClosedRing[step / 2] = 1;
                const size_t spiralThreshold = std::max<size_t>(64,
                    static_cast<size_t>(6.0 * std::sqrt((double)quadFaces.size())));
                bool isSpiral = members.size() > spiralThreshold;
                if (!isSpiral) {
                    // Detect self-crossing closed ring (visits the same quad along both directions).
                    std::vector<size_t> qIds;
                    qIds.reserve(members.size());
                    for (size_t step : members)
                        qIds.push_back(step / 2);
                    std::sort(qIds.begin(), qIds.end());
                    if (std::adjacent_find(qIds.begin(), qIds.end()) != qIds.end())
                        isSpiral = true;
                }
                if (isSpiral) {
                    ++stats.spiralRings;
                    for (size_t step : members)
                        faceInSpiralRing[step / 2] = 1;
                }
            }
            size_t closedFaces = 0;
            for (uint8_t flag : faceInClosedRing) {
                if (flag)
                    ++closedFaces;
            }
            stats.facesInClosedRings = closedFaces;
            stats.ringClosedFacePct = 100.0 * (double)closedFaces / (double)quadFaces.size();
            stats.boundaryPiercedRings = piercedRings;
            if (stats.boundaryEdgeCount > 0 && !rings.empty()) {
                stats.haveBoundaryPiercedRing = true;
                stats.boundaryPiercedRingPct = 100.0 * (double)piercedRings / (double)rings.size();
            }
            size_t spiralFaces = 0;
            for (uint8_t flag : faceInSpiralRing) {
                if (flag)
                    ++spiralFaces;
            }
            stats.spiralRingFacePct = 100.0 * (double)spiralFaces / (double)quadFaces.size();
            if (!ringLengths.empty()) {
                stats.ringLengthMax = (size_t)*std::max_element(ringLengths.begin(), ringLengths.end());
                std::vector<double> lengthsForMedian(ringLengths);
                stats.ringLengthMedian = (size_t)detail::percentileLinear(lengthsForMedian, 0.5);
            }
        }
    }

    // The output edge table and the mean output edge length every distance below
    // is scaled by.  Returns false when there is no output topology or no output
    // edge with a length; the flow fields are then left unavailable rather than
    // partially filled.
    bool prepareOutputFrame(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces, FlowReference& reference)
    {
        reference.outputTopology = detail::buildTopology(vertices, faces);
        const std::vector<detail::EdgeRecord>& edges = reference.outputTopology.edges;
        double meanEdgeLength = 0.0;
        if (!edges.empty()) {
            double sum = 0.0;
            for (const detail::EdgeRecord& edge : edges)
                sum += edge.length;
            meanEdgeLength = sum / (double)edges.size();
        }
        if (!(meanEdgeLength > 0.0))
            return false;
        reference.meanEdgeLength = meanEdgeLength;
        return true;
    }

    // The reference surface reduced to what the numbers need: an area weighted
    // normal per reference vertex (the edge-flow block turns those into curvature
    // directions) and the feature edge set (the crease blocks measure against its
    // midpoints).  Returns false where the reference does not triangulate.
    bool prepareReferenceFeatures(const std::vector<Vector3>& referenceVertices,
        const std::vector<std::vector<size_t>>& referenceFaces, double featureDegreesInput,
        FlowReference& reference)
    {
        std::vector<std::vector<size_t>> referenceTriangles;
        detail::fanTriangulate(referenceFaces, &referenceTriangles);
        if (referenceTriangles.empty())
            return false;

        std::vector<Vector3> triangleNormals(referenceTriangles.size());
        std::vector<double> triangleAreas(referenceTriangles.size());
        std::vector<Vector3> referenceNormals(referenceVertices.size());
        for (size_t triangle = 0; triangle < referenceTriangles.size(); ++triangle) {
            const std::vector<size_t>& corners = referenceTriangles[triangle];
            if (corners[0] >= referenceVertices.size() || corners[1] >= referenceVertices.size()
                || corners[2] >= referenceVertices.size())
                continue;
            const Vector3& a = referenceVertices[corners[0]];
            const Vector3& b = referenceVertices[corners[1]];
            const Vector3& c = referenceVertices[corners[2]];
            Vector3 normal = Vector3::crossProduct(b - a, c - a);
            const double len = (normal).length();
            triangleAreas[triangle] = 0.5 * len;
            if (len > detail::kEpsilon)
                normal = Vector3(normal.x() / len, normal.y() / len, normal.z() / len);
            else
                normal = Vector3();
            triangleNormals[triangle] = normal;
            // Area-weighted vertex normals, the same accumulation the consumer's
            // vertex_normals() does: a normal that ignores the face area makes a
            // densely tessellated patch outvote a sparse one.
            for (size_t corner = 0; corner < 3; ++corner) {
                Vector3& accumulator = referenceNormals[corners[corner]];
                accumulator.setData(accumulator.x() + normal.x() * triangleAreas[triangle],
                    accumulator.y() + normal.y() * triangleAreas[triangle],
                    accumulator.z() + normal.z() * triangleAreas[triangle]);
            }
        }
        for (Vector3& normal : referenceNormals) {
            const double len = (normal).length();
            if (len > detail::kEpsilon)
                normal = Vector3(normal.x() / len, normal.y() / len, normal.z() / len);
            else
                normal = Vector3();
        }
        reference.vertexNormals = std::move(referenceNormals);

        // Reference creases: an edge whose dihedral angle is at least 35 degrees, or
        // an edge the reference surface ends at.  35 is the consumer's feature_deg.
        std::vector<Vector3> creaseMidpoints;
        std::vector<Vector3> creaseDirections;
        {
            struct ReferenceEdge {
                size_t firstTriangle = 0;
                size_t secondTriangle = (size_t)-1;
                size_t faceCount = 0;
                size_t first = 0;
                size_t second = 0;
            };
            std::unordered_map<detail::EdgeKey, size_t, detail::EdgeKeyHash> edgeIndex;
            std::vector<ReferenceEdge> referenceEdges;
            edgeIndex.reserve(referenceTriangles.size() * 3);
            referenceEdges.reserve(referenceTriangles.size() * 3);
            for (size_t triangle = 0; triangle < referenceTriangles.size(); ++triangle) {
                const std::vector<size_t>& corners = referenceTriangles[triangle];
                for (size_t corner = 0; corner < 3; ++corner) {
                    const size_t a = corners[corner];
                    const size_t b = corners[(corner + 1) % 3];
                    if (a >= referenceVertices.size() || b >= referenceVertices.size())
                        continue;
                    const detail::EdgeKey key = detail::makeEdgeKey(a, b);
                    const auto found = edgeIndex.find(key);
                    if (found == edgeIndex.end()) {
                        ReferenceEdge edge;
                        edge.first = key.first;
                        edge.second = key.second;
                        edge.faceCount = 1;
                        edge.firstTriangle = triangle;
                        edgeIndex.emplace(key, referenceEdges.size());
                        referenceEdges.push_back(edge);
                    } else {
                        ReferenceEdge& edge = referenceEdges[found->second];
                        if (2 == ++edge.faceCount)
                            edge.secondTriangle = triangle;
                    }
                }
            }
            // The threshold the caller asked for, clamped to something a dihedral can
            // distinguish: --feature-deg is what the consumer varies when it compares
            // its own feature set with ours, so it must reach this pass.
            const double featureDegrees = clampFeatureDegrees(featureDegreesInput);
            creaseMidpoints.reserve(referenceEdges.size() / 8 + 16);
            for (const ReferenceEdge& edge : referenceEdges) {
                if (edge.first >= referenceVertices.size() || edge.second >= referenceVertices.size())
                    continue;
                bool crease = false;
                if (edge.faceCount < 2) {
                    crease = true;
                } else {
                    double cosine = Vector3::dotProduct(triangleNormals[edge.firstTriangle],
                        triangleNormals[edge.secondTriangle]);
                    cosine = std::clamp(cosine, -1.0, 1.0);
                    crease = std::acos(cosine) * 180.0 / std::numbers::pi >= featureDegrees;
                }
                if (!crease)
                    continue;
                const Vector3& a = referenceVertices[edge.first];
                const Vector3& b = referenceVertices[edge.second];
                creaseMidpoints.push_back(Vector3((a.x() + b.x()) * 0.5, (a.y() + b.y()) * 0.5,
                    (a.z() + b.z()) * 0.5));
                const Vector3 cDiff = b - a;
                const double cLen = (cDiff).length();
                creaseDirections.push_back(cLen > detail::kEpsilon ? cDiff * (1.0 / cLen) : Vector3());
            }
        }
        reference.creaseMidpoints = std::move(creaseMidpoints);
        reference.creaseDirections = std::move(creaseDirections);
        return true;
    }

    // Two directions, and the *source-to-output* one is the field the consumer's gate
    // reads, because "did every crease get an edge" is the question a model has to
    // answer to be usable.
    //
    // - creaseCoverageSourceToOutputPct (reported as creaseCoveragePct): of the
    //   input's feature edges, the share whose midpoint is within 0.5 * mean output
    //   edge length of a sample point of some output edge.  Recall.
    // - creaseCoverageOutputToSourcePct: of the samples on the output's edge set, the
    //   share within that distance of a feature midpoint.  Precision, and it reads
    //   3-10x lower on the same file because a 20k mesh has far more edges than a
    //   scan has creases.  Reported so a reader comparing against a single-field
    //   report keeps their number, never as the field a gate compares.
    void collectCreaseCoverage(const std::vector<Vector3>& vertices,
        const FlowReference& reference, const detail::PointGrid& creaseGrid,
        double tolerance, double featureDegreesInput, FlowStats& stats)
    {
        const detail::SoupTopology& outputTopology = reference.outputTopology;
        const std::vector<Vector3>& creaseMidpoints = reference.creaseMidpoints;
        const std::vector<Vector3>& creaseDirections = reference.creaseDirections;
        const size_t edgeCount = outputTopology.edges.size();
        std::vector<Vector3> outputSamples(edgeCount * 3);
        std::vector<char> sampleCovered(edgeCount * 3, 0);
        const double positions[3] = { 0.17, 0.5, 0.83 };
        tbb::parallel_for(tbb::blocked_range<size_t>(0, edgeCount),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t e = range.begin(); e != range.end(); ++e) {
                    const detail::EdgeRecord& edge = outputTopology.edges[e];
                    const Vector3& a = vertices[edge.first];
                    const Vector3& b = vertices[edge.second];
                    for (size_t k = 0; k < 3; ++k) {
                        const double position = positions[k];
                        const Vector3 sample(a.x() + (b.x() - a.x()) * position,
                            a.y() + (b.y() - a.y()) * position,
                            a.z() + (b.z() - a.z()) * position);
                        outputSamples[3 * e + k] = sample;
                        if ((size_t)-1 != creaseGrid.nearest(sample, tolerance, nullptr))
                            sampleCovered[3 * e + k] = 1;
                    }
                }
            });
        const size_t samples = outputSamples.size();
        size_t covered = 0;
        for (const char hit : sampleCovered) {
            if (hit)
                ++covered;
        }
        if (samples > 0) {
            stats.haveCrease = true;
            // Report the threshold that was used, not the one that was asked for:
            // the clamp is invisible otherwise, and a caller that passed 179.5
            // would read back a number the crease mask never applied.
            stats.creaseFeatureDegrees = clampFeatureDegrees(featureDegreesInput);
            stats.creaseCoverageOutputToSourcePct = 100.0 * (double)covered / (double)samples;
        }
        // Recall: every source feature edge midpoint against the output's samples.
        const size_t featureEdges = creaseMidpoints.size();
        size_t featureEdgesCovered = 0;
        if (!outputSamples.empty()) {
            detail::PointGrid outputGrid;
            outputGrid.build(outputSamples, tolerance);
            std::vector<char> featureHit(featureEdges, 0);
            std::vector<double> featureAlignDeg(featureEdges, -1.0);
            tbb::parallel_for(tbb::blocked_range<size_t>(0, featureEdges),
                [&](const tbb::blocked_range<size_t>& range) {
                    for (size_t idx = range.begin(); idx != range.end(); ++idx) {
                        const size_t hitSample = outputGrid.nearest(creaseMidpoints[idx], tolerance, nullptr);
                        if ((size_t)-1 != hitSample) {
                            featureHit[idx] = 1;
                            const size_t outEdgeIdx = hitSample / 3;
                            if (outEdgeIdx < outputTopology.edges.size() && idx < creaseDirections.size()
                                && !creaseDirections[idx].isZero()) {
                                const detail::EdgeRecord& oe = outputTopology.edges[outEdgeIdx];
                                const Vector3 oDiff = vertices[oe.second] - vertices[oe.first];
                                const double oLen = (oDiff).length();
                                if (oLen > detail::kEpsilon) {
                                    const double cosA = std::clamp(
                                        std::fabs(Vector3::dotProduct(creaseDirections[idx], oDiff * (1.0 / oLen))),
                                        0.0, 1.0);
                                    featureAlignDeg[idx] = std::acos(cosA) * 180.0 / std::numbers::pi;
                                }
                            }
                        }
                    }
                });
            std::vector<double> validAlign;
            validAlign.reserve(featureEdges);
            size_t within15 = 0;
            for (size_t idx = 0; idx < featureEdges; ++idx) {
                if (featureHit[idx])
                    ++featureEdgesCovered;
                if (featureAlignDeg[idx] >= 0.0) {
                    validAlign.push_back(featureAlignDeg[idx]);
                    if (featureAlignDeg[idx] <= 15.0)
                        ++within15;
                }
            }
            if (!validAlign.empty()) {
                stats.haveCreaseAlign = true;
                std::vector<double> forP50(validAlign);
                std::vector<double> forP95(validAlign);
                stats.creaseAlignP50Deg = detail::percentileLinear(forP50, 0.50);
                stats.creaseAlignP95Deg = detail::percentileLinear(forP95, 0.95);
                stats.creaseAlignWithin15Pct = 100.0 * (double)within15 / (double)validAlign.size();
            }
        }
        if (featureEdges > 0) {
            stats.creaseCoverageSourceToOutputPct = 100.0 * (double)featureEdgesCovered / (double)featureEdges;
            // The aligned field: same name the consumer's gate reads, same direction,
            // same tolerance, so the two numbers answer the same question.
            stats.creaseCoveragePct = stats.creaseCoverageSourceToOutputPct;
        }
    }

    // A pole (valence != 4) on a crease is where an edge loop has to start or
    // stop, which is a modelling decision; the same pole in the middle of a flat
    // panel is a defect.  The consumer's gate reads the share on the crease as
    // a sign of *intent*, so it is measured here where the crease midpoints are
    // already in hand.
    void collectPoleStats(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& faces, const FlowReference& reference,
        const detail::PointGrid& creaseGrid, FlowStats& stats)
    {
        const double meanEdgeLength = reference.meanEdgeLength;
        // One edge table gives both: the valence of each vertex (unique edges,
        // not face corners) and which vertices a boundary edge touches.
        std::unordered_map<detail::EdgeKey, size_t, detail::EdgeKeyHash> edgeUses;
        edgeUses.reserve(faces.size() * 2);
        for (const std::vector<size_t>& face : faces) {
            for (size_t corner = 0; corner < face.size(); ++corner) {
                const size_t a = face[corner];
                const size_t b = face[(corner + 1) % face.size()];
                ++edgeUses[detail::makeEdgeKey(a, b)];
            }
        }
        std::unordered_map<size_t, size_t> valence;
        std::vector<char> onBorder(vertices.size(), 0);
        valence.reserve(vertices.size());
        for (const auto& [edgeKey, useCount] : edgeUses) {
            ++valence[edgeKey.first];
            ++valence[edgeKey.second];
            if (useCount != 2) {
                if (edgeKey.first < vertices.size())
                    onBorder[edgeKey.first] = 1;
                if (edgeKey.second < vertices.size())
                    onBorder[edgeKey.second] = 1;
            }
        }
        size_t poles = 0;
        size_t polesOnFeature = 0;
        for (const auto& [vertex, vertexValence] : valence) {
            if (vertex >= vertices.size())
                continue;
            if (4 == vertexValence)
                continue;
            if (vertex < onBorder.size() && onBorder[vertex])
                continue; // a border vertex is irregular by construction
            ++poles;
            // 1.5 mean edges, not the 0.5 the coverage above uses: a pole is
            // where a loop stops, and a loop may stop one face away from the
            // crease.  quad_metrics.py uses exactly this band, so the two
            // numbers answer the same question on the same file.
            if ((size_t)-1 != creaseGrid.nearest(vertices[vertex], 1.5 * meanEdgeLength, nullptr))
                ++polesOnFeature;
        }
        stats.poleCount = poles;
        if (poles > 0)
            stats.poleOnFeaturePct = 100.0 * (double)polesOnFeature / (double)poles;
    }

    // An output edge the remesher folded (dihedral above 45 degrees) that no
    // reference feature explains is a shading seam the reference surface does
    // not have.  The distance that decides "explains" is two output mean
    // edges, the same band the coverage uses scaled up.
    void collectFalseCreaseStats(const std::vector<Vector3>& vertices,
        const FlowReference& reference, FlowStats& stats)
    {
        const detail::SoupTopology& outputTopology = reference.outputTopology;
        const std::vector<Vector3>& creaseMidpoints = reference.creaseMidpoints;
        const double meanEdgeLength = reference.meanEdgeLength;
        const double falseTolerance = 2.0 * meanEdgeLength;
        detail::PointGrid falseGrid;
        falseGrid.build(creaseMidpoints, falseTolerance);
        for (const detail::EdgeRecord& edge : outputTopology.edges) {
            if (edge.dihedralDeg <= 45.0)
                continue;
            ++stats.outputCreaseEdges;
            const Vector3& a = vertices[edge.first];
            const Vector3& b = vertices[edge.second];
            const Vector3 midpoint((a.x() + b.x()) * 0.5, (a.y() + b.y()) * 0.5,
                (a.z() + b.z()) * 0.5);
            if ((size_t)-1 == falseGrid.nearest(midpoint, falseTolerance, nullptr))
                ++stats.falseCreaseCount;
        }
    }

    // The reference surface's curvature directions, and the median anisotropy
    // below which a direction is noise rather than a direction.  Everything the
    // edge-flow block compares an output edge against is built here, once.
    void prepareCurvatureField(const std::vector<Vector3>& referenceVertices,
        const std::vector<Vector3>& referenceNormals, CurvatureField& field)
    {
        const size_t neighbourhood = std::min<size_t>(10,
            std::max<size_t>(3, referenceVertices.size() > 1 ? referenceVertices.size() - 1 : 3));
        detail::PointGrid referenceGrid;
        referenceGrid.build(referenceVertices, 0.0);
        std::vector<Vector3> minimumDirections(referenceVertices.size());
        std::vector<double> anisotropy(referenceVertices.size(), 0.0);

        // Per reference vertex, fit the 2x2 shape operator in its own tangent
        // frame over its k nearest neighbours, then take the eigenvector of the
        // smaller curvature magnitude.  A crossed field, so the direction is only
        // meaningful where the anisotropy (|k_max| - |k_min|) is above the median.
        const auto fitOne = [&](size_t vertex) {
            if (referenceVertices.size() < 4)
                return;
            std::vector<std::pair<double, size_t>> neighbours;
            referenceGrid.nearestK(referenceVertices[vertex], neighbourhood, &neighbours);
            if (neighbours.size() < 3)
                return;
            const Vector3& normal = referenceNormals[vertex];
            // Local frame: the axis the normal is least aligned with, crossed with
            // the normal, keeps the frame well conditioned on every orientation.
            int axisIndex = 0;
            double smallestAlignment = std::fabs(normal.x());
            if (std::fabs(normal.y()) < smallestAlignment) {
                smallestAlignment = std::fabs(normal.y());
                axisIndex = 1;
            }
            if (std::fabs(normal.z()) < smallestAlignment) {
                smallestAlignment = std::fabs(normal.z());
                axisIndex = 2;
            }
            Vector3 axis;
            axis[axisIndex] = 1.0;
            Vector3 tangent1 = Vector3::crossProduct(normal, axis);
            double tangentLength = (tangent1).length();
            if (tangentLength < detail::kEpsilon)
                tangentLength = 1.0;
            tangent1 = Vector3(tangent1.x() / tangentLength, tangent1.y() / tangentLength,
                tangent1.z() / tangentLength);
            const Vector3 tangent2 = Vector3::crossProduct(normal, tangent1);

            double m00 = 0.0, m01 = 0.0, m11 = 0.0;
            double r0 = 0.0, r1 = 0.0, r2 = 0.0, r3 = 0.0;
            for (const auto& [distSq, index] : neighbours) {
                (void)distSq;
                const Vector3 delta = referenceVertices[index] - referenceVertices[vertex];
                const Vector3 normalDelta = referenceNormals[index] - normal;
                const double du = Vector3::dotProduct(delta, tangent1);
                const double dv = Vector3::dotProduct(delta, tangent2);
                const double g1 = -Vector3::dotProduct(normalDelta, tangent1);
                const double g2 = -Vector3::dotProduct(normalDelta, tangent2);
                m00 += du * du;
                m01 += du * dv;
                m11 += dv * dv;
                r0 += du * g1;
                r1 += dv * g1;
                r2 += du * g2;
                r3 += dv * g2;
            }
            const double determinant = m00 * m11 - m01 * m01;
            // fitOne is the per-vertex lambda: a degenerate frame skips the vertex
            // rather than dividing by a clamped determinant.
            if (std::fabs(determinant) < 1e-18)
                return;
            const double s00 = (m11 * r0 - m01 * r1) / determinant;
            const double s01 = (-m01 * r0 + m00 * r1) / determinant;
            const double s10 = (m11 * r2 - m01 * r3) / determinant;
            const double s11 = (-m01 * r2 + m00 * r3) / determinant;
            const double a = s00;
            const double b = 0.5 * (s01 + s10);
            const double d = s11;
            const double trace = a + d;
            const double difference = a - d;
            const double discriminant = std::sqrt(std::max(difference * difference + 4.0 * b * b, 0.0));
            const double k1 = 0.5 * (trace + discriminant);
            const double k2 = 0.5 * (trace - discriminant);
            double ex = b;
            double ey = k2 - a;
            if (std::fabs(ex) < 1e-15 && std::fabs(ey) < 1e-15) {
                ex = 1.0;
                ey = 0.0;
            }
            double inPlaneLength = std::sqrt(ex * ex + ey * ey);
            if (inPlaneLength < detail::kEpsilon)
                inPlaneLength = 1.0;
            ex /= inPlaneLength;
            ey /= inPlaneLength;
            // Magnitudes, not signs: the sign of a fitted eigenvalue depends on
            // the normal convention, so comparing signed values flips the minimum
            // direction on half the model and the mask goes empty.
            const double magnitude1 = std::fabs(k1);
            const double magnitude2 = std::fabs(k2);
            const bool swap = magnitude2 > magnitude1;
            const double mx = swap ? -ey : ex;
            const double my = swap ? ex : ey;
            double directionLength = std::sqrt(mx * mx + my * my);
            if (directionLength < detail::kEpsilon)
                directionLength = 1.0;
            Vector3 direction(tangent1.x() * (mx / directionLength) + tangent2.x() * (my / directionLength),
                tangent1.y() * (mx / directionLength) + tangent2.y() * (my / directionLength),
                tangent1.z() * (mx / directionLength) + tangent2.z() * (my / directionLength));
            const double directionNorm = (direction).length();
            if (directionNorm > detail::kEpsilon)
                direction = Vector3(direction.x() / directionNorm, direction.y() / directionNorm,
                    direction.z() / directionNorm);
            minimumDirections[vertex] = direction;
            anisotropy[vertex] = std::max(magnitude1, magnitude2) - std::min(magnitude1, magnitude2);
        };

        tbb::parallel_for(tbb::blocked_range<size_t>(0, referenceVertices.size()),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t vertex = range.begin(); vertex != range.end(); ++vertex)
                    fitOne(vertex);
            });

        std::vector<double> anisotropyForMedian(anisotropy);
        const double threshold = std::max(detail::percentileLinear(anisotropyForMedian, 0.5), 1e-6);

        double referenceDiagonal = 0.0;
        if (!referenceVertices.empty()) {
            Vector3 minimum = referenceVertices[0];
            Vector3 maximum = referenceVertices[0];
            for (const Vector3& point : referenceVertices) {
                for (int axis = 0; axis < 3; ++axis) {
                    minimum[axis] = std::min(minimum[axis], point[axis]);
                    maximum[axis] = std::max(maximum[axis], point[axis]);
                }
            }
            referenceDiagonal = (maximum - minimum).length();
        }
        field.grid = std::move(referenceGrid);
        field.minimumDirections = std::move(minimumDirections);
        field.anisotropy = std::move(anisotropy);
        field.threshold = threshold;
        field.referenceDiagonal = referenceDiagonal;
    }

    // For every output edge, the angle between the edge and the minimum curvature
    // direction of the nearest reference vertex, folded into 0..45: a curvature
    // field is a crossed field, so an edge along the direction and an edge across
    // it are both "following the flow".
    void collectEdgeFlowStats(const std::vector<Vector3>& vertices,
        const FlowReference& reference, const CurvatureField& field, FlowStats& stats)
    {
        const detail::SoupTopology& outputTopology = reference.outputTopology;
        const detail::PointGrid& referenceGrid = field.grid;
        const std::vector<Vector3>& minimumDirections = field.minimumDirections;
        const std::vector<double>& anisotropy = field.anisotropy;
        const double threshold = field.threshold;
        const double referenceDiagonal = field.referenceDiagonal;
        const size_t outEdgeCount = outputTopology.edges.size();
        std::vector<double> perEdgeAngle(outEdgeCount, -1.0);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, outEdgeCount),
            [&](const tbb::blocked_range<size_t>& range) {
                for (size_t e = range.begin(); e != range.end(); ++e) {
                    const detail::EdgeRecord& edge = outputTopology.edges[e];
                    const Vector3& a = vertices[edge.first];
                    const Vector3& b = vertices[edge.second];
                    Vector3 direction = b - a;
                    const double edgeLength = (direction).length();
                    if (edgeLength < detail::kEpsilon)
                        direction = Vector3();
                    else
                        direction = Vector3(direction.x() / edgeLength, direction.y() / edgeLength,
                            direction.z() / edgeLength);
                    const Vector3 midpoint((a.x() + b.x()) * 0.5, (a.y() + b.y()) * 0.5,
                        (a.z() + b.z()) * 0.5);
                    const size_t nearest = referenceGrid.nearest(midpoint, referenceDiagonal * 2.0 + 1.0,
                        nullptr);
                    if ((size_t)-1 == nearest)
                        continue;
                    if (anisotropy[nearest] < threshold)
                        continue;
                    double cosine = std::fabs(Vector3::dotProduct(direction, minimumDirections[nearest]));
                    cosine = std::clamp(cosine, 0.0, 1.0);
                    const double folded = std::acos(cosine) * 180.0 / std::numbers::pi;
                    // A curvature field is a crossed field: an edge along the direction and
                    // an edge across it are both "following the flow", so the angle folds
                    // into 0..45.
                    perEdgeAngle[e] = std::min(folded, 90.0 - folded);
                }
            });
        std::vector<double> angles;
        angles.reserve(outEdgeCount);
        for (const double angle : perEdgeAngle) {
            if (angle >= 0.0)
                angles.push_back(angle);
        }
        if (angles.size() >= 30) {
            size_t within = 0;
            for (double angle : angles) {
                if (angle <= 15.0)
                    ++within;
            }
            std::vector<double> anglesForMedian(angles);
            stats.haveEdgeFlow = true;
            stats.edgeFlowAlignP50Deg = detail::percentileLinear(anglesForMedian, 0.5);
            stats.edgeFlowWithin15Pct = 100.0 * (double)within / (double)angles.size();
            stats.edgeFlowEvaluatedEdges = angles.size();
        }
    }
} // namespace

FlowStats collectFlow(const std::vector<Vector3>& vertices,
    const std::vector<std::vector<size_t>>& faces,
    const std::vector<Vector3>& referenceVertices,
    const std::vector<std::vector<size_t>>& referenceFaces,
    double featureDegreesInput)
{
    FlowStats stats;

    collectRingStats(vertices, faces, stats);
    // boundaryEdgeCount / boundaryLoopCount are reported beside the ring metric
    // exactly as topology.exported defines them (#241).
    const TopologyStats topology = analyzeTopology(vertices, faces);
    stats.boundaryEdgeCount = topology.boundaryEdges;
    stats.boundaryLoopCount = topology.boundaryLoops;

    if (faces.empty() || referenceVertices.empty() || referenceFaces.empty())
        return stats;

    FlowReference reference;
    if (!prepareOutputFrame(vertices, faces, reference))
        return stats;
    if (!prepareReferenceFeatures(referenceVertices, referenceFaces, featureDegreesInput,
            reference))
        return stats;
    stats.referenceCreaseEdges = reference.creaseMidpoints.size();

    // The feature grid is what the coverage and the pole block both ask, so it is
    // built once here and handed to both.  It stays empty on a smooth closed
    // reference (no creases at all); the pole and false-crease numbers are still
    // defined there, so those two blocks run unconditionally.
    detail::PointGrid creaseGrid;
    if (!reference.creaseMidpoints.empty()) {
        const double tolerance = 0.5 * reference.meanEdgeLength;
        creaseGrid.build(reference.creaseMidpoints, tolerance);
        collectCreaseCoverage(vertices, reference, creaseGrid, tolerance,
            featureDegreesInput, stats);
    }
    collectPoleStats(vertices, faces, reference, creaseGrid, stats);
    collectFalseCreaseStats(vertices, reference, stats);

    CurvatureField field;
    prepareCurvatureField(referenceVertices, reference.vertexNormals, field);
    collectEdgeFlowStats(vertices, reference, field, stats);

    return stats;
}

}
