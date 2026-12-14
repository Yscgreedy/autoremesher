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

// The post-process fingerprint, in its own translation unit: one self-contained
// function that only reads member settings, kept apart from autoremesher.cpp for
// the file size budget.  Every setting the post-process reads must be hashed here:
// finalizePostProcess() compares this value to decide "already applied with these
// exact settings", so a setting folded into the block but not into the hash is
// silently reused from the previous call.

#include <AutoRemesher/AutoRemesher>
#include <core/pipeline/autoremesher_impl.h>
#include <cstring>

namespace AutoRemesher {

// FNV-1a over the bit patterns of every setting the post-process reads.  Doubles
// are hashed bitwise on purpose: the question is "did the caller change a
// setting", not "is the value close".
unsigned long long AutoRemesher::postProcessFingerprint() const
{
    unsigned long long hash = 1469598103934665603ull;
    const auto mix = [&hash](unsigned long long value) {
        for (int byte = 0; byte < 8; ++byte) {
            hash ^= (value >> (byte * 8)) & 0xffull;
            hash *= 1099511628211ull;
        }
    };
    const auto mixDouble = [&mix](double value) {
        unsigned long long bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        mix(bits);
    };
    mix((unsigned long long)m_impl->postConfig.symmetryAxis);
    mix((unsigned long long)m_impl->postConfig.symmetryMode);
    mix(m_impl->postConfig.symmetryPlane.has_value() ? 1ull : 0ull);
    mix(m_impl->postConfig.symmetryKeepPositive ? 1ull : 0ull);
    mixDouble(m_impl->postConfig.symmetryPlane.value_or(0.0));
    mixDouble(m_impl->postConfig.symmetryTolerance);
    mix((unsigned long long)m_impl->postConfig.twistRelaxIterations);
    mixDouble(m_impl->postConfig.twistRelaxFraction);
    mix(m_impl->postConfig.exportUvs ? 1ull : 0ull);
    mix(m_impl->postConfig.uvPacking ? 1ull : 0ull);
    mix((unsigned long long)m_impl->postConfig.uvPackItemFaces);
    mix(m_impl->postConfig.uvPackMargin.has_value() ? 1ull : 0ull);
    mixDouble(m_impl->postConfig.uvPackMargin.value_or(-1.0));
    mix((unsigned long long)m_impl->postConfig.uvPackRepairAttempts);
    mix(m_impl->postConfig.uvSplitSelfOverlap ? 1ull : 0ull);
    mixDouble(m_impl->postConfig.uvOverlapTarget);
    mix(m_impl->postConfig.measureFlow ? 1ull : 0ull);
    mix(m_impl->postConfig.measureDeviation ? 1ull : 0ull);
    mixDouble(m_impl->postConfig.featureDegrees);
    mixDouble(m_impl->coreConfig.sharpEdgeDegrees);
    mix(m_impl->runtime.preMirrorApplied ? 1ull : 0ull);
    mix(m_impl->postConfig.transferSkinning ? 1ull : 0ull);
    // Only a non-default influence count is mixed.  Every historical run used 4,
    // and folding that 4 into the hash would change every existing report's
    // fingerprint while telling the reader nothing - the fingerprint is printed
    // (runConfig.postProcessFingerprint), and "the same run as before" is the
    // useful statement.
    if (m_impl->postConfig.maximumBoneInfluences > 4)
        mix((unsigned long long)m_impl->postConfig.maximumBoneInfluences);
    mix(m_impl->postConfig.uvPackByMaterial ? 1ull : 0ull);
    mixDouble(m_impl->postConfig.uvPaddingPixels);
    mix((unsigned long long)m_impl->postConfig.bakeResolution);
    mix((unsigned long long)m_impl->postConfig.uvRelaxIterations);
    // #106: the limit fit moves vertices, so a run that turned it on and a run that
    // did not must not look like "already done" to finalizePostProcess().  Mixed only
    // when the switch is on: the fingerprint is also the identity of a report
    // (runConfig.postProcessFingerprint), and folding three new fields into every
    // run - even a default one - would re-label every existing report for a setting
    // that changed nothing.  Off is the absence of the mix, not a different hash.
    if (m_impl->postConfig.subdLimitFit) {
        mix(1ull);
        mix((unsigned long long)m_impl->postConfig.subdLimitFitIterations);
        mixDouble(m_impl->postConfig.subdLimitFitDamping);
    }
    return hash;
}

} // namespace AutoRemesher
