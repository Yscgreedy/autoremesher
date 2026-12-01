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

// The post-process fingerprint, kept in its own translation unit: it is one
// self-contained function that only reads member settings, and autoremesher.cpp
// sits at the file size budget (postProcessFingerprint() alone is ~40 lines of
// hash and mix calls).  Moving the code is a pure move - the declaration in
// autoremesher.h and the two call sites in autoremesher.cpp do not change.

#include <AutoRemesher/AutoRemesher>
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
    mix((unsigned long long)m_symmetryAxis);
    mix((unsigned long long)m_symmetryMode);
    mix(m_symmetryPlaneKnown ? 1ull : 0ull);
    mix(m_symmetryKeepPositive ? 1ull : 0ull);
    mixDouble(m_symmetryPlane);
    mixDouble(m_symmetryTolerance);
    mix((unsigned long long)m_twistRelaxIterations);
    mixDouble(m_twistRelaxFraction);
    mix(m_exportUvs ? 1ull : 0ull);
    mix(m_uvPacking ? 1ull : 0ull);
    mix((unsigned long long)m_uvPackItemFaces);
    mix(m_uvPackMarginSet ? 1ull : 0ull);
    mixDouble(m_uvPackMargin);
    mix((unsigned long long)m_uvPackRepairAttempts);
    mix(m_uvSplitSelfOverlap ? 1ull : 0ull);
    mixDouble(m_uvOverlapTarget);
    mix(m_measureFlow ? 1ull : 0ull);
    mix(m_measureDeviation ? 1ull : 0ull);
    mixDouble(m_featureDegrees);
    mixDouble(m_sharpEdgeDegrees);
    mix(m_preMirrorApplied ? 1ull : 0ull);
    mix(m_transferSkinning ? 1ull : 0ull);
    mix(m_uvPackByMaterial ? 1ull : 0ull);
    mixDouble(m_uvPaddingPixels);
    mix((unsigned long long)m_bakeResolution);
    mix((unsigned long long)m_uvRelaxIterations);
    return hash;
}

} // namespace AutoRemesher
