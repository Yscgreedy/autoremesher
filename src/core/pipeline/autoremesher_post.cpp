#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/MeshMetrics>
#include <AutoRemesher/MeshSymmetry>
#include <AutoRemesher/UvCharts>
#include <AutoRemesher/UvUnwrap>
#include <algorithm>
#include <cmath>
#include <core/base/logging.h>
#include <core/pipeline/autoremesher_internal.h>
#include <limits>
#include <vector>

namespace AutoRemesher {

void AutoRemesher::packRemeshedUvs()
{
    m_uvPackResult = UvPackResult();
    if (m_exportUvs && m_uvPacking && !m_remeshedFaceUvs.empty()) {
        const double margin = m_uvPackMarginSet ? m_uvPackMargin : -1.0;
        const std::vector<int>* charts = m_remeshedFaceCharts.size() == m_remeshedQuads.size()
            ? &m_remeshedFaceCharts
            : nullptr;
        const std::vector<int>* materials = (m_uvPackByMaterial
                                                && m_remeshedFaceMaterialIds.size() == m_remeshedQuads.size())
            ? &m_remeshedFaceMaterialIds
            : nullptr;
        m_uvPackResult = packUvCharts(m_remeshedQuads, &m_remeshedFaceUvs,
            &m_remeshedVertexUvs, margin,
            m_uvPackItemFaces, m_uvPackRepairAttempts,
            m_uvSplitSelfOverlap, m_uvOverlapTarget, charts,
            m_uvPaddingPixels, m_bakeResolution, materials, nullptr != materials);
    }
}

void AutoRemesher::runPostProcessAndMetrics()
{
    m_symmetryStats = SymmetryStats();
    m_symmetryCheck = SymmetryCheck();
    m_symmetrySnapStats = SymmetrySnapStats();
    if (m_symmetryAxis >= 1 && m_symmetryAxis <= 3) {
        Vector3 extentMinimum;
        Vector3 extentMaximum;
        if (!m_remeshedVertices.empty()) {
            extentMinimum = m_remeshedVertices[0];
            extentMaximum = extentMinimum;
            for (const auto& vertex : m_remeshedVertices) {
                for (int i = 0; i < 3; ++i) {
                    extentMinimum[i] = std::min(extentMinimum[i], vertex[i]);
                    extentMaximum[i] = std::max(extentMaximum[i], vertex[i]);
                }
            }
        }
        const double diagonal = (extentMaximum - extentMinimum).length();
        const double tolerance = std::max(1e-12,
            m_symmetryTolerance * (diagonal > 0.0 ? diagonal : 1.0));
        m_symmetryCheck = evaluateSymmetry(m_remeshedVertices, m_remeshedQuads,
            m_symmetryAxis, m_symmetryPlane, !m_symmetryPlaneKnown, tolerance);
        if (1 == m_symmetryMode) {
            m_symmetryStats.axis = m_symmetryAxis;
            m_symmetryStats.plane = m_symmetryCheck.plane;
            m_symmetryStats.tolerance = tolerance;
            m_symmetryStats.verticesBefore = m_remeshedVertices.size();
            m_symmetryStats.verticesAfter = m_remeshedVertices.size();
        } else if (2 == m_symmetryMode) {
            const double plane = m_symmetryPlaneKnown ? m_symmetryPlane : m_symmetryCheck.plane;
            m_symmetrySnapStats = snapToPlane(&m_remeshedVertices, m_symmetryAxis, plane, tolerance);
            m_symmetryStats.axis = m_symmetryAxis;
            m_symmetryStats.plane = plane;
            m_symmetryStats.tolerance = tolerance;
            m_symmetryStats.verticesBefore = m_remeshedVertices.size();
            m_symmetryStats.verticesAfter = m_remeshedVertices.size();
            m_symmetryStats.seamVertices = m_symmetrySnapStats.snappedVertices;
        } else if (3 == m_symmetryMode) {
            const double plane = m_symmetryPlaneKnown ? m_symmetryPlane : m_symmetryCheck.plane;
            m_symmetrySnapStats = softSnapSymmetry(&m_remeshedVertices, m_symmetryAxis, plane, tolerance);
            m_symmetryStats.axis = m_symmetryAxis;
            m_symmetryStats.plane = plane;
            m_symmetryStats.tolerance = tolerance;
            m_symmetryStats.verticesBefore = m_remeshedVertices.size();
            m_symmetryStats.verticesAfter = m_remeshedVertices.size();
            m_symmetryStats.seamVertices = m_symmetrySnapStats.snappedVertices;
            m_symmetryCheck = evaluateSymmetry(m_remeshedVertices, m_remeshedQuads,
                m_symmetryAxis, plane, false, tolerance);
        } else if (4 == m_symmetryMode) {
            double mirrorPlane = m_preMirrorApplied ? m_preMirrorPlane : m_symmetryPlane;
            if (!m_preMirrorApplied && !m_symmetryPlaneKnown) {
                const SymmetryCheck inputPlane = evaluateSymmetry(m_vertices, m_triangles, m_symmetryAxis, m_symmetryPlane, true, tolerance);
                if (inputPlane.consideredVertices > 0 && inputPlane.planeEstimated) {
                    const SymmetryCheck aboutPlane = evaluateSymmetry(m_vertices, m_triangles, m_symmetryAxis, inputPlane.plane, false, tolerance);
                    if (aboutPlane.matchPct >= 80.0) {
                        mirrorPlane = inputPlane.plane;
                        if (std::fabs(mirrorPlane) <= 1e-12 * std::max(1.0, diagonal))
                            mirrorPlane = 0.0;
                    }
                }
            }
            if (m_preMirrorApplied) {
                snapHalfBoundaryToPlane(&m_remeshedVertices, m_remeshedQuads,
                    m_symmetryAxis, mirrorPlane, tolerance, m_symmetryKeepPositive);
            }
            const bool haveFaceMaterials = !m_remeshedFaceMaterialIds.empty()
                && m_remeshedFaceMaterialIds.size() == m_remeshedQuads.size();
            SymmetryResult mirrored = mirrorHalf(m_remeshedVertices, m_remeshedQuads,
                m_remeshedFaceUvs, m_remeshedVertexUvs,
                m_symmetryAxis, mirrorPlane, m_symmetryTolerance, m_symmetryKeepPositive,
                haveFaceMaterials ? &m_remeshedFaceMaterialIds : nullptr);
            m_symmetryStats = mirrored.stats;
            m_remeshedVertices = std::move(mirrored.vertices);
            m_remeshedQuads = std::move(mirrored.faces);
            m_remeshedFaceUvs = std::move(mirrored.faceUvs);
            m_remeshedVertexUvs = std::move(mirrored.vertexUvs);
            if (!mirrored.faceMaterials.empty()) {
                m_remeshedFaceMaterialIds = std::move(mirrored.faceMaterials);
            } else if (!m_remeshedFaceMaterialIds.empty()
                && m_remeshedFaceMaterialIds.size() != m_remeshedQuads.size()) {
                m_diagnostics.materialFacesDropped = m_remeshedFaceMaterialIds.size();
                m_remeshedFaceMaterialIds.clear();
            }
            m_symmetryCheck = evaluateSymmetry(m_remeshedVertices, m_remeshedQuads,
                m_symmetryAxis, mirrorPlane, false, tolerance);
            packRemeshedUvs();
        } else {
            // Mirror at a plane the run measured, not at 0: the output quad mesh is an
            // uneven sampling whose median sits 0.1 off the plane on a symmetric sphere,
            // so the plane comes from the input when the input is symmetric about it.
            double mirrorPlane = m_symmetryPlane;
            if (!m_symmetryPlaneKnown) {
                const SymmetryCheck inputPlane = evaluateSymmetry(m_vertices, m_triangles, m_symmetryAxis, m_symmetryPlane, true, tolerance);
                if (inputPlane.consideredVertices > 0 && inputPlane.planeEstimated) {
                    const SymmetryCheck aboutPlane = evaluateSymmetry(m_vertices, m_triangles, m_symmetryAxis, inputPlane.plane, false, tolerance);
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
            const bool haveFaceMaterials = !m_remeshedFaceMaterialIds.empty()
                && m_remeshedFaceMaterialIds.size() == m_remeshedQuads.size();
            SymmetryResult mirrored = mirrorHalf(m_remeshedVertices, m_remeshedQuads,
                m_remeshedFaceUvs, m_remeshedVertexUvs,
                m_symmetryAxis, mirrorPlane, m_symmetryTolerance, m_symmetryKeepPositive,
                haveFaceMaterials ? &m_remeshedFaceMaterialIds : nullptr);
            m_symmetryStats = mirrored.stats;
            m_remeshedVertices = std::move(mirrored.vertices);
            m_remeshedQuads = std::move(mirrored.faces);
            m_remeshedFaceUvs = std::move(mirrored.faceUvs);
            m_remeshedVertexUvs = std::move(mirrored.vertexUvs);
            if (!mirrored.faceMaterials.empty()) {
                m_remeshedFaceMaterialIds = std::move(mirrored.faceMaterials);
            } else if (!m_remeshedFaceMaterialIds.empty()
                && m_remeshedFaceMaterialIds.size() != m_remeshedQuads.size()) {
                // The ids could not be carried (the array did not line up with the
                // faces).  Dropping them is right - the writer skips a channel whose
                // size does not match, so a stale array is a silent loss - but it is
                // counted and reported now.
                m_diagnostics.materialFacesDropped = m_remeshedFaceMaterialIds.size();
                m_remeshedFaceMaterialIds.clear();
            }
            packRemeshedUvs();
        }
    }

    m_twistRelaxMoved = 0;
    if (m_twistRelaxIterations > 0) {
        m_twistRelaxMoved = relaxTwist(m_remeshedVertices, m_remeshedQuads,
            m_twistRelaxIterations, m_twistRelaxFraction);
    }

    // Skin transfer runs after every topology move (mirror, snap, twist) so the
    // weights describe the mesh that is actually written.
    if (m_transferSkinning && m_skinningData.valid(m_vertices.size())) {
        applySkinTransfer();
    } else {
        m_remeshedVertexJoints.clear();
        m_remeshedVertexWeights.clear();
        m_skinTransferStats = SkinTransferStats();
    }

    m_deviation = DeviationStats();
    if (m_measureDeviation)
        m_deviation = measureDeviation(m_remeshedVertices, m_vertices, m_triangles);

    m_outputStats = analyzeTopology(m_remeshedVertices, m_remeshedQuads);
    m_patchStats.remainingShells = m_outputStats.components;
    m_patchStats.reason.clear();
    if (m_patchStats.remainingShells > 2 && m_weldPatches) {
        m_patchStats.reason = (m_holeStats.ignored > 0) ? "open_holes" : "gap_exceeds_tolerance";
    } else if (m_patchStats.remainingShells > 2 && !m_weldPatches) {
        m_patchStats.reason = "no_weld_requested";
    }

    {
        Vector3 extentMinimum;
        Vector3 extentMaximum;
        if (!m_remeshedVertices.empty()) {
            extentMinimum = m_remeshedVertices[0];
            extentMaximum = extentMinimum;
            for (const auto& vertex : m_remeshedVertices) {
                for (int i = 0; i < 3; ++i) {
                    extentMinimum[i] = std::min(extentMinimum[i], vertex[i]);
                    extentMaximum[i] = std::max(extentMaximum[i], vertex[i]);
                }
            }
        }
        m_qualityStats = collectQuality(m_remeshedVertices, m_remeshedQuads,
            (extentMaximum - extentMinimum).length());
    }

    m_morphStats = collectMorph(m_remeshedVertices, m_remeshedQuads,
        m_targetTriangleCount / 2);
    if (m_measureFlow)
        m_flowStats = collectFlow(m_remeshedVertices, m_remeshedQuads, m_vertices, m_triangles,
            m_featureDegrees);
    else
        m_flowStats = collectFlow(m_remeshedVertices, m_remeshedQuads,
            std::vector<Vector3>(), std::vector<std::vector<size_t>>(), m_featureDegrees);
    m_morphStats.poleOnFeaturePct = m_flowStats.poleOnFeaturePct;
    m_morphStats.havePoleOnFeature = m_flowStats.haveCrease && m_flowStats.poleCount > 0;

    // The block above is destructive and reads a dozen settings.  Remember which
    // settings it ran with, so finalizePostProcess() can tell "nothing changed,
    // this is already done" from "the caller reconfigured me, apply again".
    m_postProcessApplied = true;
    m_postProcessAppliedFingerprint = postProcessFingerprint();
}

bool AutoRemesher::finalizePostProcess()
{
    if (m_remeshedVertices.empty() || m_remeshedQuads.empty())
        return false;

    // Idempotent: the post-process (mirror, snap, twist relax, UV packing,
    // metrics) has already been applied with these exact settings, so applying it
    // again would mirror an already mirrored mesh and re-pack packed UVs.  The
    // auto-select path relies on the opposite case: it reconfigures the winner
    // (symmetry off during the search) and finalizes, which changes the
    // fingerprint and does run the block.
    if (m_postProcessApplied && m_postProcessAppliedFingerprint == postProcessFingerprint())
        return true;

    if (m_exportUvs && m_remeshedFaceUvs.empty()) {
        std::vector<Vector2> decoupledVertexUvs;
        m_remeshedFaceCharts.clear();
        if (unwrapAppearanceUvs(m_remeshedVertices, m_remeshedQuads, m_sharpEdgeDegrees,
                &m_remeshedFaceUvs, &decoupledVertexUvs,
                m_remeshedFaceMaterialIds.size() == m_remeshedQuads.size() ? &m_remeshedFaceMaterialIds : nullptr,
                &m_remeshedFaceCharts, m_uvRelaxIterations)
            && m_remeshedFaceUvs.size() == m_remeshedQuads.size()) {
            if (m_uvPacking && decoupledVertexUvs.size() == m_remeshedVertices.size())
                m_remeshedVertexUvs = std::move(decoupledVertexUvs);
            bool haveUv = false;
            double minU = 0.0, maxU = 0.0, minV = 0.0, maxV = 0.0;
            const auto consider = [&](const Vector2& uv) {
                minU = haveUv ? std::min(minU, uv.x()) : uv.x();
                maxU = haveUv ? std::max(maxU, uv.x()) : uv.x();
                minV = haveUv ? std::min(minV, uv.y()) : uv.y();
                maxV = haveUv ? std::max(maxV, uv.y()) : uv.y();
                haveUv = true;
            };
            for (const auto& uv : m_remeshedVertexUvs)
                consider(uv);
            for (const auto& fUvs : m_remeshedFaceUvs)
                for (const auto& uv : fUvs)
                    consider(uv);
            const double extent = haveUv ? std::max(maxU - minU, maxV - minV) : 0.0;
            if (extent > 0.0) {
                for (auto& uv : m_remeshedVertexUvs) {
                    uv.setX((uv.x() - minU) / extent);
                    uv.setY((uv.y() - minV) / extent);
                }
                for (auto& fUvs : m_remeshedFaceUvs) {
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
