/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the Software), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:
 *
 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED AS IS, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */

// Appearance-UV layout: the one owner of "unwrap -> normalise -> pack".
//
// mergeIslandOutputs() builds the channels island by island (each island gets
// its own unwrap and a stripe along U) and then hands the assembled channels to
// finish().  finalizePostProcess() builds the channels for the whole mesh and
// hands them to the same finish().  Packing after a mirror goes through the
// same packer/state check.  Callers no longer decide when to re-pack: finish()
// remembers the fingerprint of the layout it last packed and is a no-op for an
// unchanged layout, so the entry point itself is idempotent.
#ifndef AUTO_REMESHER_PIPELINE_APPEARANCE_UV_H
#define AUTO_REMESHER_PIPELINE_APPEARANCE_UV_H

#include <AutoRemesher/AutoRemesher>
#include <AutoRemesher/UvCharts>

#include <cstddef>
#include <vector>

namespace AutoRemesher::detail {

// One island's unwrap result.  valid mirrors what the merge loop accepted:
// face uvs and a chart per face, with the chart partition complete.  The
// decoupled vertex uvs are only carried when uv packing asked for them and
// their count matches the island's vertices.
struct AppearanceUvIsland {
    bool valid = false;
    std::vector<std::vector<Vector2>> faceUvs;
    std::vector<Vector2> vertexUvs;
    std::vector<int> charts;
    bool hasDecoupledVertexUvs = false;
};

struct AppearanceUvSettings {
    bool exportUvs = true;
    bool uvPacking = true;
    double sharpEdgeDegrees = 0.0;
    int uvRelaxIterations = 0;
    std::optional<double> uvPackMargin;
    size_t uvPackItemFaces = 0;
    size_t uvPackRepairAttempts = 3;
    bool uvSplitSelfOverlap = true;
    double uvOverlapTarget = 1.0;
    double uvPaddingPixels = 0.0;
    size_t bakeResolution = 2048;
    bool uvPackByMaterial = false;
};

// Views over the output channels owned by the caller (the result's arrays and
// the runtime's pack-fingerprint memory).
struct AppearanceUvLayout {
    const std::vector<std::vector<size_t>>* quads = nullptr;
    std::vector<std::vector<Vector2>>* faceUvs = nullptr;
    std::vector<Vector2>* vertexUvs = nullptr;
    std::vector<int>* faceCharts = nullptr;
    const std::vector<int>* faceMaterials = nullptr;
    UvPackResult* packResult = nullptr;
    bool* packedValid = nullptr;
    unsigned long long* packedFingerprint = nullptr;
};

class AppearanceUv {
public:
    AppearanceUv(const AppearanceUvSettings& settings, const AppearanceUvLayout& layout);

    // Unwrap one island for the merge path.  Honours exportUvs and the
    // AR_LEGACY_UV opt-out; an unavailable or partial unwrap returns invalid.
    AppearanceUvIsland unwrapIsland(const std::vector<Vector3>& vertices,
        const std::vector<std::vector<size_t>>& quads,
        const std::vector<int>* faceMaterials) const;

    // Lay one island out on its own stripe along U and advance uvCursor.  The
    // bounds span whichever channels are included; omitted channels are neither
    // measured nor shifted.
    void placeIslandStripe(std::vector<std::vector<Vector2>>& faceUvs, bool includeFaceUvs,
        std::vector<Vector2>& vertexUvs, bool includeVertexUvs,
        double* uvCursor) const;

    // The single exit for the merged/final output:
    //   unwrapMissing     - if face uvs are empty, unwrap the whole mesh first
    //                       (finalizePostProcess path);
    //   normalizeExisting - rescale the channels into the unit square before
    //                       packing (the merge epilogue's assembled stripes).
    // A whole-mesh unwrap that ran always normalises its output.  Packing is
    // skipped when the layout and settings match the last packed fingerprint.
    void finish(const std::vector<Vector3>& vertices,
        bool unwrapMissing,
        bool normalizeExisting) const;

    // Pack the current result channels (the old packRemeshedUvs entry).
    void pack() const;

private:
    void packIfChanged() const;

    AppearanceUvSettings m_settings;
    AppearanceUvLayout m_layout;
};

} // namespace AutoRemesher::detail

#endif
