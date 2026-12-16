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
 *  The above copyright notice and this permission notice shall be included in
 *  all copies or substantial portions of the Software.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *  SOFTWARE.
 */

// Post-process identities, in their own translation unit.
//
// Two separate, versioned values live here:
//   * postProcessFingerprint() is the report/settings identity: every post-process
//     setting is mixed unconditionally, so it also serves as the configuration half
//     of the "already applied" check.
//   * postProcessKeys() separates destructive work from independent updates
//     to groups, transferred skin and measurements on the finished cage.
//
// Keep the settings hash complete: postProcessAppliedFingerprint is emitted as
// runConfig.postProcessFingerprint.  Do not add conditional "old report" skips;
// change kSettingsFingerprintVersion instead and record the new baseline.

#include <AutoRemesher/AutoRemesher>
#include <core/pipeline/autoremesher_impl.h>

#include <array>
#include <bit>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace AutoRemesher {

namespace {

    constexpr unsigned long long kSettingsFingerprintVersion = 2;
    constexpr unsigned long long kInputFingerprintVersion = 2;

    // FNV-1a over 64-bit words; doubles are hashed by bit pattern because the
    // question is "did the caller change a value", not "is it close".
    class FingerprintBuilder {
    public:
        void mix(unsigned long long value)
        {
            for (int byte = 0; byte < 8; ++byte) {
                m_hash ^= (value >> (byte * 8)) & 0xffull;
                m_hash *= 1099511628211ull;
            }
        }

        void mixSigned(long long value) { mix(static_cast<unsigned long long>(value)); }
        void mixBool(bool value) { mix(value ? 1ull : 0ull); }

        void mixDouble(double value)
        {
            static_assert(sizeof(unsigned long long) == sizeof(value));
            static_assert(std::is_trivially_copyable_v<double>);
            mix(std::bit_cast<unsigned long long>(value));
        }

        void mixVector3(const Vector3& value)
        {
            mixDouble(value.x());
            mixDouble(value.y());
            mixDouble(value.z());
        }

        void mixVector3s(const std::vector<Vector3>& values)
        {
            mix(static_cast<unsigned long long>(values.size()));
            for (const Vector3& value : values)
                mixVector3(value);
        }

        void mixDoubles(const std::vector<double>& values)
        {
            mix(static_cast<unsigned long long>(values.size()));
            for (const double value : values)
                mixDouble(value);
        }

        void mixInts(const std::vector<int>& values)
        {
            mix(static_cast<unsigned long long>(values.size()));
            for (const int value : values)
                mixSigned(value);
        }

        void mixUsageIntents(const std::vector<UsageIntent>& values)
        {
            mix(static_cast<unsigned long long>(values.size()));
            for (const UsageIntent value : values)
                mixSigned(static_cast<int>(value));
        }

        void mixFaces(const std::vector<std::vector<size_t>>& faces)
        {
            mix(static_cast<unsigned long long>(faces.size()));
            for (const std::vector<size_t>& face : faces) {
                mix(static_cast<unsigned long long>(face.size()));
                for (const size_t index : face)
                    mix(static_cast<unsigned long long>(index));
            }
        }

        void mixJointQuads(const std::vector<std::array<int, 4>>& values)
        {
            mix(static_cast<unsigned long long>(values.size()));
            for (const std::array<int, 4>& value : values)
                for (const int component : value)
                    mixSigned(component);
        }

        void mixWeightQuads(const std::vector<std::array<double, 4>>& values)
        {
            mix(static_cast<unsigned long long>(values.size()));
            for (const std::array<double, 4>& value : values)
                for (const double component : value)
                    mixDouble(component);
        }

        void mixStrings(const std::vector<std::string>& values)
        {
            mix(static_cast<unsigned long long>(values.size()));
            for (const std::string& value : values) {
                mix(static_cast<unsigned long long>(value.size()));
                for (const unsigned char byte : value)
                    mix(byte);
            }
        }

        unsigned long long value() const { return m_hash; }

    private:
        unsigned long long m_hash = 1469598103934665603ull;
    };

} // namespace

unsigned long long AutoRemesher::postProcessFingerprint(bool geometryOnly) const
{
    FingerprintBuilder fingerprint;
    fingerprint.mix(kSettingsFingerprintVersion);

    const auto& post = m_impl->postConfig;
    fingerprint.mixSigned(post.symmetryAxis);
    fingerprint.mixSigned(post.symmetryMode);
    fingerprint.mixBool(post.symmetryPlane.has_value());
    fingerprint.mixBool(post.symmetryKeepPositive);
    fingerprint.mixDouble(post.symmetryPlane.value_or(0.0));
    fingerprint.mixDouble(post.symmetryTolerance);
    fingerprint.mixSigned(post.twistRelaxIterations);
    fingerprint.mixDouble(post.twistRelaxFraction);
    fingerprint.mixBool(post.exportUvs);
    fingerprint.mixBool(post.uvPacking);
    fingerprint.mix(static_cast<unsigned long long>(post.uvPackItemFaces));
    fingerprint.mixBool(post.uvPackMargin.has_value());
    fingerprint.mixDouble(post.uvPackMargin.value_or(-1.0));
    fingerprint.mixSigned(post.uvPackRepairAttempts);
    fingerprint.mixBool(post.uvSplitSelfOverlap);
    fingerprint.mixDouble(post.uvOverlapTarget);
    // The full, externally reported identity always mixes every setting.
    // The internal geometry projection omits settings belonging to other keys.
    if (!geometryOnly) {
        fingerprint.mixBool(post.measureFlow);
        fingerprint.mixBool(post.measureDeviation);
        fingerprint.mixDouble(post.featureDegrees);
    }
    fingerprint.mixDouble(m_impl->coreConfig.sharpEdgeDegrees);
    fingerprint.mixBool(m_impl->runtime.preMirrorApplied);
    fingerprint.mixDouble(m_impl->runtime.preMirrorPlane);
    if (!geometryOnly) {
        fingerprint.mixBool(post.transferSkinning);
        fingerprint.mixSigned(post.maximumBoneInfluences);
    }
    fingerprint.mixBool(post.uvPackByMaterial);
    fingerprint.mixDouble(post.uvPaddingPixels);
    fingerprint.mix(static_cast<unsigned long long>(post.bakeResolution));
    fingerprint.mixSigned(post.uvRelaxIterations);
    fingerprint.mixBool(post.subdLimitFit);
    if (!geometryOnly || post.subdLimitFit) {
        fingerprint.mixSigned(post.subdLimitFitIterations);
        fingerprint.mixDouble(post.subdLimitFitDamping);
    }
    if (!geometryOnly) {
        fingerprint.mixBool(m_impl->coreConfig.weldPatches);
        fingerprint.mix(static_cast<unsigned long long>(m_impl->coreConfig.targetTriangleCount));
    }
    return fingerprint.value();
}

AutoRemesher::PostProcessKeys AutoRemesher::postProcessKeys() const
{
    const auto& input = m_impl->input;
    const auto& post = m_impl->postConfig;
    FingerprintBuilder geometry;
    geometry.mix(kInputFingerprintVersion);
    geometry.mix(postProcessFingerprint(true));
    geometry.mixVector3s(input.vertices);
    geometry.mixFaces(input.triangles);

    FingerprintBuilder groups;
    groups.mixInts(input.faceGroupIds);

    FingerprintBuilder metrics;
    metrics.mixBool(post.measureFlow);
    metrics.mixBool(post.measureDeviation);
    metrics.mixDouble(post.featureDegrees);
    metrics.mixBool(m_impl->coreConfig.weldPatches);
    metrics.mix(static_cast<unsigned long long>(m_impl->coreConfig.targetTriangleCount));
    // Keep tracking upstream attributes conservatively, but never replay
    // geometry just because the caller edited them after remesh().
    metrics.mixVector3s(input.vertexNormals);
    metrics.mixVector3s(input.faceCornerNormals);
    metrics.mixDoubles(input.vertexDensityWeights);
    metrics.mixUsageIntents(input.faceIntents);

    FingerprintBuilder skin;
    skin.mixBool(post.transferSkinning);
    skin.mixSigned(post.maximumBoneInfluences);
    skin.mixInts(input.faceMaterialIds);
    skin.mixInts(input.skinningFaceMaterials);

    const auto& skinning = input.skinningData;
    skin.mixVector3s(skinning.boneDirections);
    skin.mixJointQuads(skinning.vertexJoints);
    skin.mixWeightQuads(skinning.vertexWeights);
    skin.mixJointQuads(skinning.vertexJoints2);
    skin.mixWeightQuads(skinning.vertexWeights2);
    skin.mixStrings(skinning.jointNames);
    skin.mixVector3s(skinning.jointPositions);

    // SharedPreprocessContext is immutable through this API, so its identity is a
    // sufficient digest; the skin index it points at is derived from the source.
    const SharedPreprocessContext* shared = input.sharedPreprocess.get();
    skin.mixBool(shared != nullptr);
    if (shared) {
        skin.mix(static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(shared)));
        skin.mix(static_cast<unsigned long long>(shared->sourceVertexCount));
        skin.mix(static_cast<unsigned long long>(shared->sourceTriangleCount));
        skin.mixDouble(shared->meshArea);
        skin.mixBool(shared->skinIndex != nullptr);
        if (shared->skinIndex)
            skin.mix(static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(shared->skinIndex.get())));
    }
    return { geometry.value(), groups.value(), skin.value(), metrics.value() };
}

} // namespace AutoRemesher
