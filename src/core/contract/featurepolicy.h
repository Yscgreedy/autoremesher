/*
 *  Copyright (c) 2026 Jeremy HU <jeremy-at-dust3d dot org>. All rights reserved.
 *
 *  Permission is hereby granted, free of charge, to any person obtaining a copy
 *  of this software and associated documentation files (the "Software"), to deal
 *  in the Software without restriction, including without limitation the rights
 *  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *  copies of the Software, and to permit persons to whom the Software is
 *  furnished to do so, subject to the following conditions:

 *  The above copyright notice and this permission notice shall be included in all
 *  copies or substantial portions of the Software.

 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */
#ifndef AUTO_REMESHER_FEATURE_POLICY_H
#define AUTO_REMESHER_FEATURE_POLICY_H

namespace AutoRemesher {

// How a run treats feature edges, selected by the preset rather than inferred
// from an angle.  #230: seven places used to read "sharpEdgeDegrees <= 48" as a
// stand-in for "hard-surface mode" and the candidate builder read the preset
// name itself; that made --sharp-edge silently switch whole algorithm branches
// and made two presets disagree on what the threshold meant.
//
// The rule now: the preset chooses this policy once (CLI Options::featurePolicy),
// --sharp-edge / --feature-deg only decide which edges are detected as features,
// and every consumer (cover alignment, frame-field feature acceptance, singularity
// penalty, crease-corner pinning, crease-angle guard, decimation locking,
// candidate direction) reads this value through the options structs it already
// receives.  Organic is the historical default and turns every hard-surface
// protection off; HardSurface turns the crease-preserving set on.
enum class FeaturePolicy {
    Organic = 0,
    HardSurface = 1,
};

inline bool isHardSurface(FeaturePolicy policy)
{
    return policy == FeaturePolicy::HardSurface;
}

} // namespace AutoRemesher

#endif // AUTO_REMESHER_FEATURE_POLICY_H
