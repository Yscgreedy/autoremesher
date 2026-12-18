#include <AutoRemesher/TopologyStats>

#include <algorithm>
#include <array>
#include <iostream>
#include <map>
#include <set>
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

using Edge = std::pair<size_t, size_t>;
using EdgeFaces = std::map<Edge, std::vector<size_t>>;

Edge edgeKey(size_t from, size_t to)
{
    return std::minmax(from, to);
}

EdgeFaces indexEdgeFaces(const std::vector<Face>& faces)
{
    EdgeFaces edgeFaces;
    for (size_t faceId = 0; faceId < faces.size(); ++faceId) {
        const auto& face = faces[faceId];
        for (size_t i = 0; i < face.size(); ++i)
            edgeFaces[edgeKey(face[i], face[(i + 1) % face.size()])].push_back(faceId);
    }
    return edgeFaces;
}

enum class LoopCheck {
    NotSimple,
    NotInterior,
    Separating,
    Nonseparating
};

// The fixture is one closed, orientable manifold shell. Removing dual arcs
// across the cycle checks whether the rest of that shell stays connected.
LoopCheck checkLoop(const std::vector<size_t>& loop, const std::vector<Face>& faces, const EdgeFaces& edgeFaces)
{
    if (loop.size() < 3 || std::set<size_t>(loop.begin(), loop.end()).size() != loop.size())
        return LoopCheck::NotSimple;

    std::set<Edge> barriers;
    for (size_t i = 0; i < loop.size(); ++i) {
        const auto edge = edgeKey(loop[i], loop[(i + 1) % loop.size()]);
        const auto use = edgeFaces.find(edge);
        if (use == edgeFaces.end() || use->second.size() != 2 || use->second[0] == use->second[1])
            return LoopCheck::NotInterior;
        barriers.insert(edge);
    }

    std::vector<bool> visited(faces.size(), false);
    std::vector<size_t> pending { 0 };
    visited.front() = true;
    size_t reached = 0;
    while (!pending.empty()) {
        const size_t faceId = pending.back();
        pending.pop_back();
        ++reached;
        const auto& face = faces[faceId];
        for (size_t i = 0; i < face.size(); ++i) {
            const auto edge = edgeKey(face[i], face[(i + 1) % face.size()]);
            if (barriers.contains(edge))
                continue;
            for (const size_t peer : edgeFaces.at(edge)) {
                if (visited[peer])
                    continue;
                visited[peer] = true;
                pending.push_back(peer);
            }
        }
    }
    return reached == faces.size() ? LoopCheck::Nonseparating : LoopCheck::Separating;
}

bool sameBounds(const std::vector<size_t>& loop, const std::vector<Vector3>& vertices,
    const AutoRemesher::HandleGenerator& generator)
{
    if (loop.size() != generator.loopEdges || loop.empty())
        return false;
    for (size_t axis = 0; axis < 3; ++axis) {
        const auto [low, high] = std::ranges::minmax_element(loop, {}, [&](size_t id) { return vertices[id][axis]; });
        if (vertices[*low][axis] != generator.min[axis] || vertices[*high][axis] != generator.max[axis])
            return false;
    }
    return true;
}

// Split only the two local fans at each cycle vertex. The two coincident rims
// are deliberately left open; their indices, not their positions, separate them.
bool verifyOpenedLoop(const std::vector<size_t>& loop, const std::vector<Vector3>& vertices,
    const std::vector<Face>& faces, const EdgeFaces& edgeFaces)
{
    auto openedVertices = vertices;
    auto openedFaces = faces;
    const size_t firstDuplicate = vertices.size();
    for (size_t i = 0; i < loop.size(); ++i) {
        const size_t vertexId = loop[i];
        const size_t previous = loop[(i + loop.size() - 1) % loop.size()];
        const size_t next = loop[(i + 1) % loop.size()];
        const auto outgoing = edgeKey(vertexId, next);
        const auto incoming = edgeKey(previous, vertexId);
        const auto& sides = edgeFaces.at(outgoing);
        const auto directedSide = [&](size_t faceId) {
            const auto& face = faces[faceId];
            const size_t position = std::ranges::find(face, vertexId) - face.begin();
            return position < face.size() && face[(position + 1) % face.size()] == next;
        };
        if (directedSide(sides[0]) == directedSide(sides[1]))
            return false;

        const size_t duplicate = openedVertices.size();
        openedVertices.push_back(vertices[vertexId]);
        std::vector<size_t> pending { directedSide(sides[0]) ? sides[0] : sides[1] };
        std::set<size_t> fan { pending.front() };
        while (!pending.empty()) {
            const size_t faceId = pending.back();
            pending.pop_back();
            auto corner = std::ranges::find(openedFaces[faceId], vertexId);
            if (corner == openedFaces[faceId].end())
                return false;
            *corner = duplicate;
            const auto& face = faces[faceId];
            for (size_t e = 0; e < face.size(); ++e) {
                const auto pair = edgeKey(face[e], face[(e + 1) % face.size()]);
                if ((pair.first != vertexId && pair.second != vertexId) || pair == incoming || pair == outgoing)
                    continue;
                for (const size_t peer : edgeFaces.at(pair)) {
                    if (fan.insert(peer).second)
                        pending.push_back(peer);
                }
            }
        }
    }

    // The opened mesh must contain exactly the two copies of the known cycle.
    std::set<Edge> expectedRims;
    for (size_t i = 0; i < loop.size(); ++i) {
        const size_t next = (i + 1) % loop.size();
        expectedRims.insert(edgeKey(loop[i], loop[next]));
        expectedRims.insert(edgeKey(firstDuplicate + i, firstDuplicate + next));
    }
    std::set<Edge> actualBoundary;
    for (const auto& [edge, adjacent] : indexEdgeFaces(openedFaces)) {
        if (adjacent.size() == 1)
            actualBoundary.insert(edge);
    }
    if (actualBoundary != expectedRims)
        return false;

    for (size_t f = 0; f < faces.size(); ++f) {
        for (size_t c = 0; c < faces[f].size(); ++c) {
            for (size_t axis = 0; axis < 3; ++axis) {
                if (openedVertices[openedFaces[f][c]][axis] != vertices[faces[f][c]][axis])
                    return false;
            }
        }
    }
    const auto opened = AutoRemesher::analyzeTopology(openedVertices, openedFaces);
    return opened.genusWellDefined && opened.genusTotal == static_cast<double>(holes - 1)
        && opened.components == 1 && opened.boundaryLoops == 2
        && opened.boundaryEdges == 2 * loop.size()
        && opened.nonManifoldEdges == 0 && opened.degenerateFaces == 0
        && opened.nonOrientableComponents == 0 && opened.inconsistentWindingEdges == 0;
}

bool verify(const std::vector<Vector3>& vertices, const std::vector<Face>& faces)
{
    const auto stats = AutoRemesher::analyzeTopology(vertices, faces);
    if (!stats.genusWellDefined || stats.genusTotal != static_cast<double>(holes)
        || stats.components != 1 || stats.genusPerComponent.size() != 1
        || stats.boundaryEdges != 0 || stats.boundaryLoops != 0
        || stats.nonManifoldEdges != 0 || stats.degenerateFaces != 0
        || stats.nonOrientableComponents != 0) {
        std::cerr << "Expected one closed manifold plate of genus " << holes
                  << "; got genus " << stats.genusTotal << ", components " << stats.components << '\n';
        return false;
    }
    const auto edgeFaces = indexEdgeFaces(faces);
    auto openFaces = faces;
    openFaces.erase(openFaces.begin());
    if (checkLoop(faces.front(), faces, edgeFaces) != LoopCheck::Separating
        || checkLoop(faces.front(), openFaces, indexEdgeFaces(openFaces)) != LoopCheck::NotInterior
        || checkLoop({ faces.front()[0], faces.front()[1], faces.front()[0] }, faces, edgeFaces) != LoopCheck::NotSimple
        || checkLoop({ faces.front()[0], faces.front()[1], vertices.size() }, faces, edgeFaces) != LoopCheck::NotInterior) {
        std::cerr << "Independent loop check accepted a separating or malformed path\n";
        return false;
    }
    for (const size_t cap : { size_t(0), size_t(3), 2 * holes }) {
        const auto handles = AutoRemesher::collectHandles(vertices, faces, cap);
        const auto paths = AutoRemesher::collectHandleLoops(vertices, faces, cap);
        if (handles.size() != 1 || handles.front().firstFace != stats.genusPerComponent.front().firstFace
            || handles.front().generatorCount != 2 * holes
            || handles.front().generators.size() != cap || handles.front().truncated != (cap < 2 * holes)
            || std::ranges::any_of(handles.front().generators, [](const auto& generator) {
                   return generator.loopEdges < 3;
               })) {
            std::cerr << "Invalid tree-cotree basis count or truncation at cap " << cap << '\n';
            return false;
        }
        if (paths.size() != 1 || paths.front().firstFace != handles.front().firstFace
            || paths.front().loops.size() != cap) {
            std::cerr << "Ordered generator paths did not match the summary at cap " << cap << '\n';
            return false;
        }
        for (size_t i = 0; i < cap; ++i) {
            const auto& loop = paths.front().loops[i];
            const auto result = checkLoop(loop, faces, edgeFaces);
            if (result != LoopCheck::Nonseparating || !sameBounds(loop, vertices, handles.front().generators[i])) {
                std::cerr << "Generator " << i << " at cap " << cap
                          << " is not a simple interior nonseparating cycle matching its summary\n";
                return false;
            }
            if (cap == 2 * holes && !verifyOpenedLoop(loop, vertices, faces, edgeFaces)) {
                std::cerr << "Opening generator " << i
                          << " did not preserve geometry and produce two manifold rims\n";
                return false;
            }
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
