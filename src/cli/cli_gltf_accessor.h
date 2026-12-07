/*
 * AutoRemesher headless CLI - glTF accessor decoding.
 *
 * Every importer in the CLI (mesh, skins, morph targets, colours, custom
 * attributes, and the read-back the report uses to measure the file it wrote)
 * asks the same question: "give me accessor N as numbers".  The answer lives
 * here, once, instead of being re-derived by each reader: bufferView bounds,
 * byteStride, normalized integers, and the sparse-accessor refusal.
 *
 * cli_gltf_scene.cpp keeps the scene graph and the pipeline hand-off; this is
 * the container's arithmetic.
 */
#ifndef AUTO_REMESHER_CLI_GLTF_ACCESSOR_H
#define AUTO_REMESHER_CLI_GLTF_ACCESSOR_H

#include "cli_json.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace cli {

inline uint32_t readLe32(const uint8_t* p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint16_t readLe16(const uint8_t* p)
{
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

inline float readLeFloat(const uint8_t* p)
{
    const uint32_t bits = readLe32(p);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(float));
    return value;
}

inline size_t componentSize(int componentType)
{
    switch (componentType) {
    case 5120:
    case 5121:
        return 1;
    case 5122:
    case 5123:
        return 2;
    case 5125:
    case 5126:
        return 4;
    default:
        return 0;
    }
}

inline size_t componentCount(std::string_view type)
{
    if (type == "SCALAR")
        return 1;
    if (type == "VEC2")
        return 2;
    if (type == "VEC3")
        return 3;
    if (type == "VEC4")
        return 4;
    if (type == "MAT2")
        return 4;
    if (type == "MAT3")
        return 9;
    if (type == "MAT4")
        return 16;
    return 0;
}

struct AccessorView {
    const uint8_t* data = nullptr;
    size_t count = 0;
    size_t components = 0;
    size_t componentType = 0;
    size_t stride = 0;
    bool normalized = false;
};

// Resolve one accessor to a view over the BIN chunk.  Refuses sparse accessors
// (the pipeline never writes them) and anything that runs past its bufferView.
bool resolveAccessor(const JsonValue& document, const std::vector<uint8_t>& bin, int index,
    AccessorView* out, std::string* error);
double readComponentAsDouble(const uint8_t* p, size_t componentType, bool normalized);
// `wanted` is the component count the caller expects; a mismatch is an error, not
// a resize, because a VEC3 read as VEC4 re-indexes every later element.
bool readAccessorFloat(const JsonValue& document, const std::vector<uint8_t>& bin, int index,
    size_t wanted, std::vector<float>* out, std::string* error);
bool readAccessorUint(const JsonValue& document, const std::vector<uint8_t>& bin, int index,
    size_t wanted, std::vector<uint32_t>* out, std::string* error);
// COLOR_0 is VEC3/VEC4 in any component type glTF allows for colours, normalized.
bool readColorAccessor(const JsonValue& document, const std::vector<uint8_t>& bin, int index,
    std::vector<std::array<float, 4>>* out, size_t* componentsOut, std::string* error);

} // namespace cli

#endif
