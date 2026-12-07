#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/UvUnwrap>
#include <algorithm>
#include <cmath>
#include <core/base/logging.h>
#include <core/geom/deviation.h>
#include <core/geom/subdlimit.h>
#include <core/pipeline/autoremesher_impl.h>
#include <core/pipeline/autoremesher_internal.h>
#include <limits>
#include <vector>

namespace AutoRemesher {

void AutoRemesher::packRemeshedUvs()
{
    m_impl->result.uvPackResult = UvPackResult();
    if (m_impl->postConfig.exportUvs && m_impl->postConfig.uvPacking && !m_impl->result.remeshedFaceUvs.empty()) {
        const double margin = m_impl->postConfig.uvPackMargin.value_or(-1.0);
        const std::vector<int>* charts = m_impl->result.remeshedFaceCharts.size() == m_impl->result.remeshedQuads.size()
            ? &m_impl->result.remeshedFaceCharts
            : nullptr;
        const std::vector<int>* materials = (m_impl->postConfig.uvPackByMaterial
                                                && m_impl->result.remeshedFaceMaterialIds.size() == m_impl->result.remeshedQuads.size())
            ? &m_impl->result.remeshedFaceMaterialIds
            : nullptr;
        m_impl->result.uvPackResult = packUvCharts(m_impl->result.remeshedQuads, &m_impl->result.remeshedFaceUvs,
            &m_impl->result.remeshedVertexUvs, margin,
            m_impl->postConfig.uvPackItemFaces, m_impl->postConfig.uvPackRepairAttempts,
            m_impl->postConfig.uvSplitSelfOverlap, m_impl->postConfig.uvOverlapTarget, charts,
            m_impl->postConfig.uvPaddingPixels, m_impl->postConfig.bakeResolution, materials, nullptr != materials);
    }
}

void AutoRemesher::runPostProcessAndMetrics()
{
    m_impl->result.symmetryStats = SymmetryStats();
    m_impl->result.symmetryCheck = SymmetryCheck();
    m_impl->result.symmetrySnapStats = SymmetrySnapStats();
    if (m_impl->postConfig.symmetryAxis >= 1 && m_impl->postConfig.symmetryAxis <= 3) {
        Vector3 extentMinimum;
        Vector3 extentMaximum;
        if (!m_impl->result.remeshedVertices.empty()) {
            extentMinimum = m_impl->result.remeshedVertices[0];
            extentMaximum = extentMinimum;
            for (const auto& vertex : m_impl->result.remeshedVertices) {
                for (int i = 0; i < 3; ++i) {
                    extentMinimum[i] = std::min(extentMinimum[i], vertex[i]);
                    extentMaximum[i] = std::max(extentMaximum[i], vertex[i]);
                }
            }
        }
        const double diagonal = (extentMaximum - extentMinimum).length();
        const double tolerance = std::max(1e-12,
            m_impl->postConfig.symmetryTolerance * (diagonal > 0.0 ? diagonal : 1.0));
        m_impl->result.symmetryCheck = evaluateSymmetry(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
            m_impl->postConfig.symmetryAxis, m_impl->postConfig.symmetryPlane.value_or(0.0), !m_impl->postConfig.symmetryPlane.has_value(), tolerance);
        if (1 == m_impl->postConfig.symmetryMode) {
            m_impl->result.symmetryStats.axis = m_impl->postConfig.symmetryAxis;
            m_impl->result.symmetryStats.plane = m_impl->result.symmetryCheck.plane;
            m_impl->result.symmetryStats.tolerance = tolerance;
            m_impl->result.symmetryStats.verticesBefore = m_impl->result.remeshedVertices.size();
            m_impl->result.symmetryStats.verticesAfter = m_impl->result.remeshedVertices.size();
        } else if (2 == m_impl->postConfig.symmetryMode) {
            const double plane = m_impl->postConfig.symmetryPlane.value_or(m_impl->result.symmetryCheck.plane);
            m_impl->result.symmetrySnapStats = snapToPlane(&m_impl->result.remeshedVertices, m_impl->postConfig.symmetryAxis, plane, tolerance);
            m_impl->result.symmetryStats.axis = m_impl->postConfig.symmetryAxis;
            m_impl->result.symmetryStats.plane = plane;
            m_impl->result.symmetryStats.tolerance = tolerance;
            m_impl->result.symmetryStats.verticesBefore = m_impl->result.remeshedVertices.size();
            m_impl->result.symmetryStats.verticesAfter = m_impl->result.remeshedVertices.size();
            m_impl->result.symmetryStats.seamVertices = m_impl->result.symmetrySnapStats.snappedVertices;
        } else if (3 == m_impl->postConfig.symmetryMode) {
            const double plane = m_impl->postConfig.symmetryPlane.value_or(m_impl->result.symmetryCheck.plane);
            m_impl->result.symmetrySnapStats = softSnapSymmetry(&m_impl->result.remeshedVertices, m_impl->postConfig.symmetryAxis, plane, tolerance);
            m_impl->result.symmetryStats.axis = m_impl->postConfig.symmetryAxis;
            m_impl->result.symmetryStats.plane = plane;
            m_impl->result.symmetryStats.tolerance = tolerance;
            m_impl->result.symmetryStats.verticesBefore = m_impl->result.remeshedVertices.size();
            m_impl->result.symmetryStats.verticesAfter = m_impl->result.remeshedVertices.size();
            m_impl->result.symmetryStats.seamVertices = m_impl->result.symmetrySnapStats.snappedVertices;
            m_impl->result.symmetryCheck = evaluateSymmetry(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                m_impl->postConfig.symmetryAxis, plane, false, tolerance);
        } else if (4 == m_impl->postConfig.symmetryMode) {
            double mirrorPlane = m_impl->runtime.preMirrorApplied ? m_impl->runtime.preMirrorPlane : m_impl->postConfig.symmetryPlane.value_or(0.0);
            if (!m_impl->runtime.preMirrorApplied && !m_impl->postConfig.symmetryPlane.has_value()) {
                const SymmetryCheck inputPlane = evaluateSymmetry(m_impl->input.vertices, m_impl->input.triangles, m_impl->postConfig.symmetryAxis, 0.0, true, tolerance);
                if (inputPlane.consideredVertices > 0 && inputPlane.planeEstimated) {
                    const SymmetryCheck aboutPlane = evaluateSymmetry(m_impl->input.vertices, m_impl->input.triangles, m_impl->postConfig.symmetryAxis, inputPlane.plane, false, tolerance);
                    if (aboutPlane.matchPct >= 80.0) {
                        mirrorPlane = inputPlane.plane;
                        if (std::fabs(mirrorPlane) <= 1e-12 * std::max(1.0, diagonal))
                            mirrorPlane = 0.0;
                    }
                }
            }
            if (m_impl->runtime.preMirrorApplied) {
                snapHalfBoundaryToPlane(&m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                    m_impl->postConfig.symmetryAxis, mirrorPlane, tolerance, m_impl->postConfig.symmetryKeepPositive);
            }
            const bool haveFaceMaterials = !m_impl->result.remeshedFaceMaterialIds.empty()
                && m_impl->result.remeshedFaceMaterialIds.size() == m_impl->result.remeshedQuads.size();
            SymmetryResult mirrored = mirrorHalf(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                m_impl->result.remeshedFaceUvs, m_impl->result.remeshedVertexUvs,
                m_impl->postConfig.symmetryAxis, mirrorPlane, m_impl->postConfig.symmetryTolerance, m_impl->postConfig.symmetryKeepPositive,
                haveFaceMaterials ? &m_impl->result.remeshedFaceMaterialIds : nullptr);
            m_impl->result.symmetryStats = mirrored.stats;
            m_impl->result.remeshedVertices = std::move(mirrored.vertices);
            m_impl->result.remeshedQuads = std::move(mirrored.faces);
            m_impl->result.remeshedFaceUvs = std::move(mirrored.faceUvs);
            m_impl->result.remeshedVertexUvs = std::move(mirrored.vertexUvs);
            if (!mirrored.faceMaterials.empty()) {
                m_impl->result.remeshedFaceMaterialIds = std::move(mirrored.faceMaterials);
            } else if (!m_impl->result.remeshedFaceMaterialIds.empty()
                && m_impl->result.remeshedFaceMaterialIds.size() != m_impl->result.remeshedQuads.size()) {
                m_impl->result.diagnostics.materialFacesDropped = m_impl->result.remeshedFaceMaterialIds.size();
                m_impl->result.remeshedFaceMaterialIds.clear();
            }
            m_impl->result.symmetryCheck = evaluateSymmetry(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                m_impl->postConfig.symmetryAxis, mirrorPlane, false, tolerance);
            packRemeshedUvs();
        } else {
            // Mirror at a plane the run measured, not at 0: the output quad mesh is an
            // uneven sampling whose median sits 0.1 off the plane on a symmetric sphere,
            // so the plane comes from the input when the input is symmetric about it.
            double mirrorPlane = m_impl->postConfig.symmetryPlane.value_or(0.0);
            if (!m_impl->postConfig.symmetryPlane.has_value()) {
                const SymmetryCheck inputPlane = evaluateSymmetry(m_impl->input.vertices, m_impl->input.triangles, m_impl->postConfig.symmetryAxis, 0.0, true, tolerance);
                if (inputPlane.consideredVertices > 0 && inputPlane.planeEstimated) {
                    const SymmetryCheck aboutPlane = evaluateSymmetry(m_impl->input.vertices, m_impl->input.triangles, m_impl->postConfig.symmetryAxis, inputPlane.plane, false, tolerance);
                    if (aboutPlane.matchPct >= 80.0) {
                        mirrorPlane = inputPlane.plane;
                        if (std::fabs(mirrorPlane) <= 1e-12 * std::max(1.0, diagonal))
                            mirrorPlane = 0.0;
                    }
                }
            }
            // The mirror is 1:1 per source face, so the material ids can be carried
            // through instead of being dropped: pass them in and take them back.  The
            // fallback below still exists for the case the mirror cannot honour (an
            // array that does not line up with the faces), and it counts what it lost.
            const bool haveFaceMaterials = !m_impl->result.remeshedFaceMaterialIds.empty()
                && m_impl->result.remeshedFaceMaterialIds.size() == m_impl->result.remeshedQuads.size();
            SymmetryResult mirrored = mirrorHalf(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                m_impl->result.remeshedFaceUvs, m_impl->result.remeshedVertexUvs,
                m_impl->postConfig.symmetryAxis, mirrorPlane, m_impl->postConfig.symmetryTolerance, m_impl->postConfig.symmetryKeepPositive,
                haveFaceMaterials ? &m_impl->result.remeshedFaceMaterialIds : nullptr);
            m_impl->result.symmetryStats = mirrored.stats;
            m_impl->result.remeshedVertices = std::move(mirrored.vertices);
            m_impl->result.remeshedQuads = std::move(mirrored.faces);
            m_impl->result.remeshedFaceUvs = std::move(mirrored.faceUvs);
            m_impl->result.remeshedVertexUvs = std::move(mirrored.vertexUvs);
            if (!mirrored.faceMaterials.empty()) {
                m_impl->result.remeshedFaceMaterialIds = std::move(mirrored.faceMaterials);
            } else if (!m_impl->result.remeshedFaceMaterialIds.empty()
                && m_impl->result.remeshedFaceMaterialIds.size() != m_impl->result.remeshedQuads.size()) {
                // The ids could not be carried (the array did not line up with the
                // faces).  Dropping them is right - the writer skips a channel whose
                // size does not match, so a stale array is a silent loss - but it is
                // counted and reported now.
                m_impl->result.diagnostics.materialFacesDropped = m_impl->result.remeshedFaceMaterialIds.size();
                m_impl->result.remeshedFaceMaterialIds.clear();
            }
            packRemeshedUvs();
        }
    }

    m_impl->result.twistRelaxMoved = 0;
    if (m_impl->postConfig.twistRelaxIterations > 0) {
        auto& outVerts = m_impl->result.remeshedVertices;
        const auto& outQuads = m_impl->result.remeshedQuads;
        const bool canReproject = !m_impl->input.vertices.empty() && !m_impl->input.triangles.empty()
            && !outVerts.empty() && !outQuads.empty();
        if (!canReproject) {
            m_impl->result.twistRelaxMoved = relaxTwist(outVerts, outQuads,
                m_impl->postConfig.twistRelaxIterations, m_impl->postConfig.twistRelaxFraction);
        } else {
            std::vector<std::vector<size_t>> vertexFaces(outVerts.size());
            for (size_t f = 0; f < outQuads.size(); ++f) {
                for (const size_t vi : outQuads[f]) {
                    if (vi < vertexFaces.size())
                        vertexFaces[vi].push_back(f);
                }
            }
            auto quadMinSj = [](const std::vector<Vector3>& verts, const std::vector<size_t>& face) -> double {
                if (4 != face.size())
                    return 1.0;
                const Vector3 fn = (Vector3::crossProduct(verts[face[1]] - verts[face[0]], verts[face[2]] - verts[face[0]])
                    + Vector3::crossProduct(verts[face[2]] - verts[face[0]], verts[face[3]] - verts[face[0]]))
                                       .normalized();
                if (fn.isZero())
                    return 0.0;
                double minSj = std::numeric_limits<double>::max();
                for (size_t k = 0; k < 4; ++k) {
                    const Vector3 e1 = verts[face[(k + 1) % 4]] - verts[face[k]];
                    const Vector3 e2 = verts[face[(k + 3) % 4]] - verts[face[k]];
                    const double len12 = e1.length() * e2.length();
                    if (!(len12 > 1e-24))
                        return 0.0;
                    minSj = std::min(minSj, Vector3::dotProduct(Vector3::crossProduct(e1, e2), fn) / len12);
                }
                return minSj;
            };
            auto vertexNormalAt = [&](const std::vector<Vector3>& verts, size_t v) -> Vector3 {
                Vector3 n;
                for (const size_t f : vertexFaces[v]) {
                    const auto& face = outQuads[f];
                    for (size_t i = 1; i + 1 < face.size(); ++i)
                        n += Vector3::crossProduct(verts[face[i]] - verts[face[0]], verts[face[i + 1]] - verts[face[0]]);
                }
                return n.normalized();
            };

            for (int pass = 0; pass < m_impl->postConfig.twistRelaxIterations; ++pass) {
                const std::vector<Vector3> prevVerts = outVerts;
                const size_t moved = relaxTwist(outVerts, outQuads, 1, m_impl->postConfig.twistRelaxFraction);
                if (0 == moved)
                    break;

                std::vector<size_t> movedIds;
                std::vector<Vector3> movedPts;
                std::vector<Vector3> movedNormals;
                movedIds.reserve(moved);
                movedPts.reserve(moved);
                movedNormals.reserve(moved);
                for (size_t v = 0; v < outVerts.size(); ++v) {
                    if ((outVerts[v] - prevVerts[v]).lengthSquared() > 1e-24) {
                        movedIds.push_back(v);
                        movedPts.push_back(outVerts[v]);
                        movedNormals.push_back(vertexNormalAt(prevVerts, v));
                    }
                }
                if (movedIds.empty())
                    break;

                std::vector<Vector3> projPts;
                std::vector<Vector3> projNormals;
                if (projectToSurface(movedPts, m_impl->input.vertices, m_impl->input.triangles,
                        &projPts, nullptr, &projNormals)) {
                    for (size_t k = 0; k < movedIds.size(); ++k) {
                        const size_t v = movedIds[k];
                        const bool normOk = movedNormals[k].isZero()
                            || (!projNormals[k].isZero() && Vector3::dotProduct(projNormals[k], movedNormals[k]) >= 0.5);
                        if (!normOk)
                            continue;
                        const Vector3 relaxedPos = outVerts[v];
                        outVerts[v] = projPts[k];
                        bool sjOk = true;
                        for (const size_t f : vertexFaces[v]) {
                            const double prevSj = quadMinSj(prevVerts, outQuads[f]);
                            const double newSj = quadMinSj(outVerts, outQuads[f]);
                            if ((prevSj > 0.0 && newSj <= 0.0) || (prevSj <= 0.0 && newSj < prevSj)) {
                                sjOk = false;
                                break;
                            }
                        }
                        if (!sjOk)
                            outVerts[v] = relaxedPos;
                    }
                }
                m_impl->result.twistRelaxMoved = moved;
            }
        }
    }

    // #106: the limit fit is the last geometry move before the measurement block.
    // It runs after mirror/snap/twist because those decide where the cage is at all,
    // and before the skin transfer and the deviation block because both describe the
    // mesh that is actually written: a weight mapped from a pre-fit position, or a
    // deviation measured on it, would be a number about a mesh nobody receives.
    m_impl->result.subdLimitFitStats = SubdLimitFitStats();
    if (m_impl->postConfig.subdLimitFit) {
        SubdLimitFitOptions options;
        options.iterations = m_impl->postConfig.subdLimitFitIterations;
        options.damping = m_impl->postConfig.subdLimitFitDamping;
        // The run's own --sharp-edge threshold (60 by default), not the 35-degree
        // flow threshold: on a coarse cage most neighbour pairs already differ by
        // 35 degrees, so pinning at that number would leave two thirds of the ring
        // immobile (measured: 234 of 337 vertices on a 279-quad sphere) and the fit
        // would have nothing left to correct.
        options.featureDegrees = m_impl->coreConfig.sharpEdgeDegrees;
        SubdLimitFitReport outcome;
        if (fitSubdLimitSurface(&m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
                m_impl->input.vertices, m_impl->input.triangles, options, &outcome)) {
            // The fit lives in geom, whose headers a public header may not pull in;
            // the report type is mirrored here field for field.  Any new field must
            // be copied below or the report silently loses it.
            SubdLimitFitStats& stats = m_impl->result.subdLimitFitStats;
            stats.applied = outcome.applied;
            stats.vertices = outcome.vertices;
            stats.movedVertices = outcome.movedVertices;
            stats.pinnedVertices = outcome.pinnedVertices;
            stats.boundaryEdges = outcome.boundaryEdges;
            stats.creaseEdges = outcome.creaseEdges;
            stats.nonManifoldEdges = outcome.nonManifoldEdges;
            stats.skippedProjections = outcome.skippedProjections;
            stats.clampedVertices = outcome.clampedVertices;
            stats.iterations = outcome.iterations;
            stats.damping = outcome.damping;
            stats.featureDegrees = outcome.featureDegrees;
            stats.diagonal = outcome.diagonal;
            stats.maxDisplacement = outcome.maxDisplacement;
            stats.meanDisplacement = outcome.meanDisplacement;
            stats.beforeSubdivision.samples = outcome.beforeSubdivision.samples;
            stats.beforeSubdivision.mean = outcome.beforeSubdivision.mean;
            stats.beforeSubdivision.rms = outcome.beforeSubdivision.rms;
            stats.beforeSubdivision.p95 = outcome.beforeSubdivision.p95;
            stats.beforeSubdivision.max = outcome.beforeSubdivision.max;
            stats.afterSubdivision.samples = outcome.afterSubdivision.samples;
            stats.afterSubdivision.mean = outcome.afterSubdivision.mean;
            stats.afterSubdivision.rms = outcome.afterSubdivision.rms;
            stats.afterSubdivision.p95 = outcome.afterSubdivision.p95;
            stats.afterSubdivision.max = outcome.afterSubdivision.max;
        }
    }

    // Skin transfer runs after every topology move (mirror, snap, twist) so the
    // weights describe the mesh that is actually written.
    if (m_impl->postConfig.transferSkinning && m_impl->input.skinningData.valid(m_impl->input.vertices.size())) {
        applySkinTransfer();
    } else {
        m_impl->result.remeshedVertexJoints.clear();
        m_impl->result.remeshedVertexWeights.clear();
        m_impl->result.remeshedVertexJoints2.clear();
        m_impl->result.remeshedVertexWeights2.clear();
        m_impl->result.skinTransferStats = SkinTransferStats();
    }

    m_impl->result.deviation = DeviationStats();
    if (m_impl->postConfig.measureDeviation)
        m_impl->result.deviation = measureSurfaceDeviation(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
            m_impl->input.vertices, m_impl->input.triangles);

    m_impl->result.outputStats = analyzeTopology(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads);
    m_impl->result.patchStats.remainingShells = m_impl->result.outputStats.components;
    m_impl->result.patchStats.reason.clear();
    if (m_impl->result.patchStats.remainingShells > 2 && m_impl->coreConfig.weldPatches) {
        m_impl->result.patchStats.reason = (m_impl->result.holeStats.ignored > 0) ? "open_holes" : "gap_exceeds_tolerance";
    } else if (m_impl->result.patchStats.remainingShells > 2 && !m_impl->coreConfig.weldPatches) {
        m_impl->result.patchStats.reason = "no_weld_requested";
    }

    {
        Vector3 extentMinimum;
        Vector3 extentMaximum;
        if (!m_impl->result.remeshedVertices.empty()) {
            extentMinimum = m_impl->result.remeshedVertices[0];
            extentMaximum = extentMinimum;
            for (const auto& vertex : m_impl->result.remeshedVertices) {
                for (int i = 0; i < 3; ++i) {
                    extentMinimum[i] = std::min(extentMinimum[i], vertex[i]);
                    extentMaximum[i] = std::max(extentMaximum[i], vertex[i]);
                }
            }
        }
        m_impl->result.qualityStats = collectQuality(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
            (extentMaximum - extentMinimum).length());
    }

    m_impl->result.morphStats = collectMorph(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
        m_impl->coreConfig.targetTriangleCount / 2);
    if (m_impl->postConfig.measureFlow)
        m_impl->result.flowStats = collectFlow(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads, m_impl->input.vertices, m_impl->input.triangles,
            m_impl->postConfig.featureDegrees);
    else
        m_impl->result.flowStats = collectFlow(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads,
            std::vector<Vector3>(), std::vector<std::vector<size_t>>(), m_impl->postConfig.featureDegrees);
    m_impl->result.morphStats.poleOnFeaturePct = m_impl->result.flowStats.poleOnFeaturePct;
    m_impl->result.morphStats.havePoleOnFeature = m_impl->result.flowStats.haveCrease && m_impl->result.flowStats.poleCount > 0;

    m_impl->result.remeshedFaceGroupIds.clear();
    if (!m_impl->input.faceGroupIds.empty()
        && m_impl->input.faceGroupIds.size() == m_impl->input.triangles.size()
        && !m_impl->result.remeshedQuads.empty()) {
        bool hasAnyGroup = false;
        for (const int gid : m_impl->input.faceGroupIds) {
            if (gid >= 0) {
                hasAnyGroup = true;
                break;
            }
        }
        if (hasAnyGroup) {
            m_impl->result.remeshedFaceGroupIds = detail::mapFaceGroupsToQuads(
                m_impl->input.vertices, m_impl->input.triangles, m_impl->input.faceGroupIds,
                m_impl->result.remeshedVertices, m_impl->result.remeshedQuads);
        }
    }

    // The block above is destructive and reads a dozen settings.  Remember which
    // settings it ran with, so finalizePostProcess() can tell "nothing changed,
    // this is already done" from "the caller reconfigured me, apply again".
    m_impl->runtime.postProcessApplied = true;
    m_impl->runtime.postProcessAppliedFingerprint = postProcessFingerprint();
}

bool AutoRemesher::finalizePostProcess()
{
    if (m_impl->result.remeshedVertices.empty() || m_impl->result.remeshedQuads.empty())
        return false;

    // Idempotent: the post-process (mirror, snap, twist relax, UV packing,
    // metrics) has already been applied with these exact settings, so applying it
    // again would mirror an already mirrored mesh and re-pack packed UVs.  The
    // auto-select path relies on the opposite case: it reconfigures the winner
    // (symmetry off during the search) and finalizes, which changes the
    // fingerprint and does run the block.
    if (m_impl->runtime.postProcessApplied && m_impl->runtime.postProcessAppliedFingerprint == postProcessFingerprint())
        return true;

    if (m_impl->postConfig.exportUvs && m_impl->result.remeshedFaceUvs.empty()) {
        std::vector<Vector2> decoupledVertexUvs;
        m_impl->result.remeshedFaceCharts.clear();
        if (unwrapAppearanceUvs(m_impl->result.remeshedVertices, m_impl->result.remeshedQuads, m_impl->coreConfig.sharpEdgeDegrees,
                &m_impl->result.remeshedFaceUvs, &decoupledVertexUvs,
                m_impl->result.remeshedFaceMaterialIds.size() == m_impl->result.remeshedQuads.size() ? &m_impl->result.remeshedFaceMaterialIds : nullptr,
                &m_impl->result.remeshedFaceCharts, m_impl->postConfig.uvRelaxIterations)
            && m_impl->result.remeshedFaceUvs.size() == m_impl->result.remeshedQuads.size()) {
            if (m_impl->postConfig.uvPacking && decoupledVertexUvs.size() == m_impl->result.remeshedVertices.size())
                m_impl->result.remeshedVertexUvs = std::move(decoupledVertexUvs);
            bool haveUv = false;
            double minU = 0.0, maxU = 0.0, minV = 0.0, maxV = 0.0;
            const auto consider = [&](const Vector2& uv) {
                minU = haveUv ? std::min(minU, uv.x()) : uv.x();
                maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
                minV = haveUv ? std::min(minV, uv.y()) : uv.y();
                maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
                haveUv = true;
            };
            for (const auto& uv : m_impl->result.remeshedVertexUvs)
                consider(uv);
            for (const auto& fUvs : m_impl->result.remeshedFaceUvs)
                for (const auto& uv : fUvs)
                    consider(uv);
            const double extent = haveUv ? std::max(maxU - minU, maxV - minV) : 0.0;
            if (extent > 0.0) {
                for (auto& uv : m_impl->result.remeshedVertexUvs) {
                    uv.setX((uv.x() - minU) / extent);
                    uv.setY((uv.y() - minV) / extent);
                }
                for (auto& fUvs : m_impl->result.remeshedFaceUvs) {
                    for (auto& uv : fUvs) {
                        uv.setX((uv.x() - minU) / extent);
                        uv.setY((uv.y() - minV) / extent);
                    }
                }
            }
        }
    }

    packRemeshedUvs();
    runPostProcessAndMetrics();
    refreshBudgetSummary();
    return true;
}

} // namespace AutoRemesher
