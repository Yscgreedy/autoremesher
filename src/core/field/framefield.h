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
#ifndef AUTO_REMESHER_FRAME_FIELD_H
#define AUTO_REMESHER_FRAME_FIELD_H

#include <AutoRemesher/FeaturePolicy>
#include <AutoRemesher/Vector3>
#include <cstddef>
#include <vector>

namespace AutoRemesher {

class FeatureGraph;
class SurfaceMesh;

class FrameField {
public:
    static bool create(const SurfaceMesh& mesh, double sharpEdgeDegrees,
        std::vector<Vector3>* field);
    static bool create(const SurfaceMesh& mesh, double sharpEdgeDegrees,
        std::vector<Vector3>* field,
        const std::vector<Vector3>* guideDirections,
        const std::vector<double>* guideWeights,
        double curvatureAnchorScale = 1.0,
        const std::vector<double>* faceCurvatureAnchorScale = nullptr,
        const FeatureGraph* featureGraph = nullptr,
        FeaturePolicy featurePolicy = FeaturePolicy::Organic);

    FrameField() = default;
    // Owns a solved (or externally supplied) direction per face.  The cached
    // face frames and angles are initialised together with the directions;
    // every later mutation goes through setFaceAngle so the cached angles and
    // the direction array can never disagree.
    FrameField(const SurfaceMesh& mesh, std::vector<Vector3> faceDirections);
    // Legacy adapter around a caller-owned array: writes still go through the
    // same entry points, and the borrowed array must match mesh.faceCount() and
    // outlive this object.
    FrameField(const SurfaceMesh& mesh, std::vector<Vector3>* borrowedFaceDirections);
    FrameField(const FrameField&) = delete;
    FrameField& operator=(const FrameField&) = delete;
    FrameField(FrameField&&) = default;
    FrameField& operator=(FrameField&&) = default;

    bool empty() const { return faceDirections().empty(); }
    size_t faceCount() const { return faceDirections().size(); }
    const std::vector<Vector3>& faceDirections() const;
    const Vector3& faceDirection(size_t face) const { return faceDirections()[face]; }
    const std::vector<double>& faceAngles() const { return m_angles; }
    double faceAngle(size_t face) const { return m_angles[face]; }
    const Vector3& faceFrameU(size_t face) const { return m_frameU[face]; }
    const Vector3& faceFrameV(size_t face) const { return m_frameV[face]; }

    // The single write entry for the face field after construction.  Keeping
    // the angle and the direction in lockstep here is what lets every reader
    // trust either representation.
    void setFaceAngle(size_t face, double angle);

private:
    std::vector<Vector3> m_ownedDirections;
    std::vector<Vector3>* m_borrowedDirections = nullptr;
    std::vector<Vector3> m_frameU, m_frameV;
    std::vector<double> m_angles;
    std::vector<Vector3>& mutableFaceDirections();
    void initialize(const SurfaceMesh& mesh);
};
}
#endif
