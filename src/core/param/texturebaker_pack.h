#ifndef AUTO_REMESHER_TEXTUREBAKER_PACK_H
#define AUTO_REMESHER_TEXTUREBAKER_PACK_H
#include <AutoRemesher/TextureBaker>
#include <AutoRemesher/Vector3>
#include <cstdint>

namespace AutoRemesher {

// The parts of a bake that are not about geometry: colour space, and the two
// new channels' encodings.  A caller only has to know which question to ask --
// the lookup table, the packing rule and the palette stay in the .cpp.
//
// glTF colour space: baseColorTexture and emissiveTexture are sRGB-encoded,
// every other material texture is linear.  Blending an sRGB image in 8-bit
// space darkens it (a 50/50 mix of 0 and 255 is 128 there but 188 in light), so
// a bake that skips the transfer function seams every UV island.  The table is
// IEC 61966-2-1 sampled once per 8-bit code; the reverse direction searches the
// same table, which is what keeps the two directions exact inverses instead of
// two formulas that drift.

// Linear value of an 8-bit sRGB code, in [0, 1].
float srgbDecode(uint8_t code);
// The 8-bit sRGB code whose linear value is closest to the input.  Non-finite
// input maps to 0; the result is always in [0, 255].
uint8_t srgbEncode(double linear);

// glTF puts occlusion in R, roughness in G and metallic in B of one texture,
// and a material binds that texture through both occlusionTexture and
// pbrMetallicRoughness.metallicRoughnessTexture.  The occlusion bake fills R,
// the metallicRoughness bake fills G and B.  A texel a bake did not cover -- read
// from BakeImage::coverage, not from alpha -- contributes its neutral 1.0, so a
// mip that reaches into a gutter cannot darken the AO, and the material's factors
// keep the meaning they had without the map.  Bakes of different sizes are
// resampled to the larger one so the three channels stay on the same surface
// point.  Alpha is opaque: these channels are masks.
BakeImage packOcclusionMetallicRoughness(const BakeImage& occlusion,
    const BakeImage& metallicRoughness);

// Height/Displacement: how far the high-poly surface sits in front of (positive)
// or behind (negative) the low-poly bake point, measured along the shading
// normal the renderer will use.
double heightDisplacement(const Vector3& highPoint, const Vector3& lowPoint,
    const Vector3& shadingNormal);

// Quantizes a displacement value into the material's own [minimum, maximum]
// range.  A non-finite value, or a range that carries no information (a flat
// patch: maximum <= minimum), gives kNeutralHeight -- a displacement map must
// never ship NaN or a byte outside [0, 255].
constexpr uint8_t kNeutralHeight = 128;
uint8_t encodeHeight(double value, double minimum, double maximum);

// Colour ID: one deterministic colour per id.  The hue walks the golden angle
// (137.5 degrees), so consecutive ids are far apart, while the whole map is a
// pure function of the id and reproduces byte for byte on every run and every
// thread count.  A negative id (unknown material / unassigned joint) gets the
// neutral grey, so it cannot be mistaken for a real slot.
void colorForId(int id, uint8_t* rgb);

}
#endif
