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
#ifndef AUTO_REMESHER_GEOM_EDGE_KEY_H
#define AUTO_REMESHER_GEOM_EDGE_KEY_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <utility>

namespace AutoRemesher::geom_detail {

inline constexpr uint64_t kMaxPackableVertexIndex = std::numeric_limits<uint32_t>::max();

inline bool edgeEndpointsPackable(size_t first, size_t second)
{
    return first <= kMaxPackableVertexIndex && second <= kMaxPackableVertexIndex;
}

inline uint64_t packUndirectedEdgeKey(size_t first, size_t second)
{
    const uint64_t low = first < second ? static_cast<uint64_t>(first) : static_cast<uint64_t>(second);
    const uint64_t high = first < second ? static_cast<uint64_t>(second) : static_cast<uint64_t>(first);
    return (low << 32) | high;
}

// The unpacked form, for the tables that have to read the endpoints back out or
// that cannot bound their indices to 32 bits.  Both spellings live here so a new
// caller cannot invent a third ordering of the same two vertices.
using EdgePairKey = std::pair<size_t, size_t>;

struct EdgePairKeyHash {
    size_t operator()(const EdgePairKey& key) const
    {
        const size_t first = std::hash<size_t>()(key.first);
        const size_t second = std::hash<size_t>()(key.second);
        return first ^ (second + 0x9e3779b97f4a7c15ULL + (first << 6) + (first >> 2));
    }
};

inline EdgePairKey makeEdgePairKey(size_t first, size_t second)
{
    return first < second ? EdgePairKey(first, second) : EdgePairKey(second, first);
}

} // namespace AutoRemesher::geom_detail

#endif // AUTO_REMESHER_GEOM_EDGE_KEY_H
