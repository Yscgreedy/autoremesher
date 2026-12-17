#include <AutoRemesher/TopologyStats>

#include <algorithm>
#include <array>
#include <iostream>
#include <vector>

namespace {

using AutoRemesher::Vector3;
using Face = std::vector<size_t>;

constexpr int width = 9;
constexpr int height = 7;
constexpr size_t holes = 12;
constexpr double thickness = 0.125;

bool occupied(int x, int y)
{
    return x >= 0 && x < width && y >= 0 && y < height && !(x % 2 && y % 2);
}

size_t vertex(int x, int y, int layer)
{
    return static_cast<size_t>((layer * (height + 1) + y) * (width + 1) + x);
}

void addQuad(std::vector<Face>& faces, size_t a, size_t b, size_t c, size_t d)
{
    faces.push_back({ a, b, c });
    faces.push_back({ a, c, d });
}

std::vector<Face> slabFaces()
{
    std::vector<Face> faces;
    constexpr std::array<int, 4> dx { 0, 1, 0, -1 };
    constexpr std::array<int, 4> dy { -1, 0, 1, 0 };
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            if (!occupied(x, y))
                continue;
            const std::array top {
                vertex(x, y, 1), vertex(x + 1, y, 1),
                vertex(x + 1, y + 1, 1), vertex(x, y + 1, 1)
            };
            const std::array bottom {
                vertex(x, y, 0), vertex(x + 1, y, 0),
                vertex(x + 1, y + 1, 0), vertex(x, y + 1, 0)
            };
            addQuad(faces, top[0], top[1], top[2], top[3]);
            addQuad(faces, bottom[3], bottom[2], bottom[1], bottom[0]);
            for (size_t side = 0; side < top.size(); ++side) {
                if (occupied(x + dx[side], y + dy[side]))
                    continue;
                const size_t next = (side + 1) % top.size();
                addQuad(faces, top[next], top[side], bottom[side], bottom[next]);
            }
        }
    }
    return faces;
}

bool verify(const std::vector<Vector3>& vertices, const std::vector<Face>& faces)
{
    const auto stats = AutoRemesher::analyzeTopology(vertices, faces);
    if (!stats.genusWellDefined || stats.genusTotal != static_cast<double>(holes)
        || stats.components != 1 || stats.genusPerComponent.size() != 1
        || stats.boundaryEdges != 0 || stats.boundaryLoops != 0
        || stats.nonManifoldEdges != 0 || stats.degenerateFaces != 0) {
        std::cerr << "Expected one closed manifold plate of genus " << holes
                  << "; got genus " << stats.genusTotal << ", components " << stats.components << '\n';
        return false;
    }
    for (const size_t cap : { size_t(0), size_t(3), 2 * holes }) {
        const auto handles = AutoRemesher::collectHandles(vertices, faces, cap);
        if (handles.size() != 1 || handles.front().firstFace != stats.genusPerComponent.front().firstFace
            || handles.front().generatorCount != 2 * holes
            || handles.front().generators.size() != cap || handles.front().truncated != (cap < 2 * holes)
            || std::ranges::any_of(handles.front().generators, [](const auto& generator) {
                   return generator.loopEdges < 3;
               })) {
            std::cerr << "Invalid tree-cotree basis count or truncation at cap " << cap << '\n';
            return false;
        }
    }
    return true;
}

} // namespace

int main()
{
    std::vector<Vector3> vertices;
    for (int layer = 0; layer < 2; ++layer) {
        for (int y = 0; y <= height; ++y) {
            for (int x = 0; x <= width; ++x)
                vertices.emplace_back(x + (x >= 8 ? 3.0 : 0.0), y, layer * thickness);
        }
    }
    auto faces = slabFaces();
    if (!verify(vertices, faces))
        return 1;
    std::ranges::reverse(faces);
    return verify(vertices, faces) ? 0 : 1;
}
