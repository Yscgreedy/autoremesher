/*
 * AutoRemesher headless CLI - glTF 2.0 KHR_mesh_quantization & EXT_meshopt_compression (#99).
 *
 * All helpers here are opt-in: when both --gltf-quantize and --gltf-compress
 * are off, callers never enter this module so the default GLB output remains
 * byte-for-byte identical to the uncompressed baseline.
 */
#ifndef AUTO_REMESHER_CLI_GLTF_COMPRESS_H
#define AUTO_REMESHER_CLI_GLTF_COMPRESS_H

#include "cli_json.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace cli {

struct GltfPositionQuantization {
    bool applied = false;
    double translate[3] = { 0.0, 0.0, 0.0 };
    double scale = 1.0;
};

// Deduplicated insertion into extensionsUsed (and extensionsRequired when required=true).
void addGltfExtension(JsonValue* document, const char* name, bool required);

// True when POSITION quantization via node transform composition is spec-safe:
// the mesh has at least one referencing node, none of those nodes carry a skin
// (glTF 2.0 ignores a skinned node's transform), and no animation channel targets
// any of those nodes.
bool canQuantizeMeshPositions(const JsonValue& document, size_t meshIndex, bool exportSkin);

// Quantize POSITION to UNSIGNED_SHORT (5123) normalized VEC3 with 8-byte stride
// (4x uint16_t, 4-byte aligned).  Scale covers both position extent and any morph
// target position deltas so deltas fit in [-1, 1] normalized SHORT.
size_t appendQuantizedPositionAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& positions,
    const std::vector<std::vector<float>>& morphPositions,
    GltfPositionQuantization* outQuant);

// Compose M_old * T(translate) * S(scale, scale, scale) into every node that
// draws `meshIndex`.  Preserves TRS form cleanly when the node uses TRS.
void applyPositionQuantizationToNodes(JsonValue* document,
    size_t meshIndex,
    const GltfPositionQuantization& quant);

// Quantize morph target POSITION deltas to SHORT (5122) normalized VEC3 (8-byte stride).
size_t appendQuantizedMorphPositionAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& deltas,
    double positionScale);

// Quantize NORMAL to BYTE (5120) normalized VEC3 with 4-byte stride (4x int8_t).
size_t appendQuantizedNormalAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& normals);

// Quantize TANGENT to BYTE (5120) normalized VEC4 with 4-byte stride (4x int8_t).
size_t appendQuantizedTangentAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& tangents);

// True when every UV component is finite and lies in [0, 1].
bool canQuantizeUvs(const std::vector<float>& uvs);

// Quantize TEXCOORD_0 to UNSIGNED_SHORT (5123) normalized VEC2 (4-byte stride).
size_t appendQuantizedUvAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& uvs);

// Quantize WEIGHTS_0 to UNSIGNED_SHORT (5123) normalized VEC4 (8-byte stride)
// with largest-remainder rounding so the four quantized weights sum to 65535.
size_t appendQuantizedWeightsAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& weights);

// Quantize COLOR_0 to UNSIGNED_BYTE (5121) normalized VEC3/VEC4 (4-byte stride).
size_t appendQuantizedColorAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<float>& colors,
    size_t components);

// Write an index accessor as UNSIGNED_SHORT (5123) when vertexCount < 65535,
// otherwise UNSIGNED_INT (5125).
size_t appendCompactIndexAccessor(JsonValue* document,
    std::vector<uint8_t>* bin,
    const std::vector<uint32_t>& indices,
    size_t vertexCount,
    bool isTriangleIndices);

// Compress eligible mesh attribute/index bufferViews in `document` using
// EXT_meshopt_compression, repacking `bin` (buffer 0) and maintaining the
// fallback buffer.  Already-compressed views (from earlier multi-mesh passes)
// are preserved verbatim.
bool applyMeshoptCompression(JsonValue* document,
    std::vector<uint8_t>* bin,
    size_t targetMeshIndex,
    std::string* error);

// Decode any EXT_meshopt_compression bufferViews back into uncompressed slices
// in `bin` (buffer 0) so loadGlbScene() and readGlbMeshPolygons() can read
// compressed GLBs transparently.
bool decodeMeshoptBufferViews(JsonValue* document,
    std::vector<uint8_t>* bin,
    std::string* error);

} // namespace cli

#endif
