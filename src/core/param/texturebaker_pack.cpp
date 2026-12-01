#include <core/param/texturebaker_pack.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace AutoRemesher {

namespace {

    // IEC 61966-2-1 (the sRGB transfer function), sampled once per 8-bit code.
    // Built lazily: the table is an implementation detail, so it must not appear
    // in the header where a caller could start depending on its exact values.
    const std::array<float, 256>& decodeTable()
    {
        static const std::array<float, 256> table = [] {
            std::array<float, 256> values {};
            for (size_t code = 0; code < values.size(); ++code) {
                const double encoded = static_cast<double>(code) / 255.0;
                const double linear = encoded <= 0.04045
                    ? encoded / 12.92
                    : std::pow((encoded + 0.055) / 1.055, 2.4);
                values[code] = static_cast<float>(linear);
            }
            return values;
        }();
        return table;
    }

    // HSV -> RGB, both in [0, 1].  Kept local: an id colour is a look decision,
    // and the only promise the module makes about it is determinism.
    void hueToRgb(double hue, double saturation, double value, double* rgb)
    {
        const double sector = hue * 6.0;
        const int index = static_cast<int>(std::floor(sector)) % 6;
        const double fraction = sector - std::floor(sector);
        const double p = value * (1.0 - saturation);
        const double q = value * (1.0 - saturation * fraction);
        const double t = value * (1.0 - saturation * (1.0 - fraction));
        switch (index < 0 ? index + 6 : index) {
        case 0:
            rgb[0] = value;
            rgb[1] = t;
            rgb[2] = p;
            break;
        case 1:
            rgb[0] = q;
            rgb[1] = value;
            rgb[2] = p;
            break;
        case 2:
            rgb[0] = p;
            rgb[1] = value;
            rgb[2] = t;
            break;
        case 3:
            rgb[0] = p;
            rgb[1] = q;
            rgb[2] = value;
            break;
        case 4:
            rgb[0] = t;
            rgb[1] = p;
            rgb[2] = value;
            break;
        default:
            rgb[0] = value;
            rgb[1] = p;
            rgb[2] = q;
            break;
        }
    }

    uint8_t quantize(double unit)
    {
        if (!(unit > 0.0))
            return 0;
        if (unit >= 1.0)
            return 255;
        return static_cast<uint8_t>(std::lround(unit * 255.0));
    }

}

float srgbDecode(uint8_t code)
{
    return decodeTable()[code];
}

uint8_t srgbEncode(double linear)
{
    const std::array<float, 256>& table = decodeTable();
    if (!(linear > 0.0))
        return 0; // also catches NaN and negative light
    if (linear >= 1.0)
        return 255;
    // The nearest code in linear light.  The table is monotone, so the answer is
    // one of the two neighbours a binary search lands between; searching the
    // decode table (instead of inverting the formula) is what makes
    // srgbEncode(srgbDecode(code)) == code for all 256 codes.
    size_t low = 0;
    size_t high = table.size() - 1;
    while (low + 1 < high) {
        const size_t middle = low + (high - low) / 2;
        if (static_cast<double>(table[middle]) <= linear)
            low = middle;
        else
            high = middle;
    }
    const double below = linear - static_cast<double>(table[low]);
    const double above = static_cast<double>(table[high]) - linear;
    return static_cast<uint8_t>(below <= above ? low : high);
}

BakeImage packOcclusionMetallicRoughness(const BakeImage& occlusion,
    const BakeImage& metallicRoughness)
{
    BakeImage packed;
    const bool haveOcclusion = occlusion.valid();
    const bool haveMetallicRoughness = metallicRoughness.valid();
    if (!haveOcclusion && !haveMetallicRoughness)
        return packed;
    // Both bakes normally come from one --bake-res.  When they do not, the packed
    // image takes the larger of the two and the smaller is resampled with a
    // nearest lookup: reading G of texel n from a different surface point than R
    // of texel n would misalign the three channels, which is worse than a
    // slightly blockier roughness.
    packed.width = std::max(haveOcclusion ? occlusion.width : 0,
        haveMetallicRoughness ? metallicRoughness.width : 0);
    packed.height = std::max(haveOcclusion ? occlusion.height : 0,
        haveMetallicRoughness ? metallicRoughness.height : 0);
    if (0 == packed.width || 0 == packed.height)
        return BakeImage();
    packed.pixels.assign(packed.width * packed.height * 4, 255);
    packed.coverage.assign(packed.width * packed.height, 0);
    // Nearest source texel of one bake for a texel of the packed image.
    const auto sourceTexel = [](const BakeImage& image, size_t x, size_t y,
                                 size_t width, size_t height) -> size_t {
        const size_t sourceX = std::min(image.width - 1, x * image.width / width);
        const size_t sourceY = std::min(image.height - 1, y * image.height / height);
        return sourceY * image.width + sourceX;
    };
    for (size_t y = 0; y < packed.height; ++y) {
        for (size_t x = 0; x < packed.width; ++x) {
            const size_t texel = y * packed.width + x;
            const size_t offset = texel * 4;
            // Coverage comes from the baker's own mask, never from alpha: a
            // MASK-material source with A == 0 is still a perfectly good
            // occlusion or roughness sample, and treating it as "no data" would
            // silently wipe the AO out of the map.  A bake that recorded no mask
            // (coverage empty) counts as fully covered.
            bool covered = false;
            if (haveOcclusion) {
                const size_t source = sourceTexel(occlusion, x, y, packed.width, packed.height);
                if (occlusion.covered(source)) {
                    packed.pixels[offset] = occlusion.pixels[source * 4];
                    covered = true;
                }
            }
            if (haveMetallicRoughness) {
                const size_t source = sourceTexel(metallicRoughness, x, y, packed.width, packed.height);
                if (metallicRoughness.covered(source)) {
                    packed.pixels[offset + 1] = metallicRoughness.pixels[source * 4 + 1];
                    packed.pixels[offset + 2] = metallicRoughness.pixels[source * 4 + 2];
                    covered = true;
                }
            }
            // A texel nothing covered reads as the neutral 1.0 (the 255 the
            // buffer was filled with), so a mip that reaches into a gutter cannot
            // darken the occlusion or zero the roughness.
            packed.pixels[offset + 3] = 255;
            packed.coverage[texel] = covered ? 1 : 0;
        }
    }
    return packed;
}

double heightDisplacement(const Vector3& highPoint, const Vector3& lowPoint,
    const Vector3& shadingNormal)
{
    return Vector3::dotProduct(highPoint - lowPoint, shadingNormal);
}

uint8_t encodeHeight(double value, double minimum, double maximum)
{
    if (!std::isfinite(value) || !std::isfinite(minimum) || !std::isfinite(maximum))
        return kNeutralHeight;
    const double range = maximum - minimum;
    if (!(range > 0.0) || !std::isfinite(range))
        return kNeutralHeight; // a flat patch: nothing to normalize against
    return quantize((value - minimum) / range);
}

void colorForId(int id, uint8_t* rgb)
{
    if (nullptr == rgb)
        return;
    if (id < 0) {
        rgb[0] = 128;
        rgb[1] = 128;
        rgb[2] = 128;
        return;
    }
    // Golden-angle hue walk: frac(id / phi) puts consecutive ids 222, 137, 95 ...
    // degrees apart, so two neighbouring material slots never look alike and the
    // map is a pure function of the id (no rand, no run-to-run state).
    const double hue = std::fmod(static_cast<double>(id) * 0.6180339887498949, 1.0);
    double channels[3] = { 0.0, 0.0, 0.0 };
    hueToRgb(hue, 0.85, 0.95, channels);
    for (int channel = 0; channel < 3; ++channel)
        rgb[channel] = quantize(channels[channel]);
}

} // namespace AutoRemesher
