/*
 * AutoRemesher headless CLI - little-endian byte reads.
 *
 * Shared by the glTF and mesh readers so every importer decodes scalar,
 * index, and float fields the same way.
 */
#ifndef AUTO_REMESHER_CLI_BYTES_H
#define AUTO_REMESHER_CLI_BYTES_H

#include <bit>
#include <cstdint>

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
    return std::bit_cast<float>(readLe32(p));
}

} // namespace cli

#endif
