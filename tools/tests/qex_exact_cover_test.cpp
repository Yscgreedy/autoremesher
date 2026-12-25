#include <core/extract/qexextractor.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <map>
#include <numbers>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using AutoRemesher::QExResult;
using AutoRemesher::Vector2;
using AutoRemesher::Vector3;
using Quad = std::array<size_t, 4>;
using UV = std::array<Vector2, 4>;
using Edge = std::pair<size_t, size_t>;
using Position = std::array<long long, 3>;
using FaceKey = std::array<Position, 4>;

struct Cover {
    std::vector<Vector3> vertices;
    std::vector<Quad> faces;
    std::vector<UV> uv;
};

void require(bool condition, const char* reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}

Vector2 rotate(Vector2 point, int turns)
{
    for (int k = 0; k < turns; ++k)
        point = Vector2(-point.y(), point.x());
    return point;
}

struct Transition {
    int turns;
    Vector2 offset;
    double residual;
    Vector2 apply(const Vector2& p) const { return rotate(p, turns) + offset; }
};

Vector2 corner(const Cover& cover, size_t face, size_t vertex)
{
    const auto& ids = cover.faces[face];
    const auto it = std::find(ids.begin(), ids.end(), vertex);
    require(it != ids.end(), "missing chart corner");
    return cover.uv[face][static_cast<size_t>(it - ids.begin())];
}

Transition transition(const Cover& c, size_t from, size_t to, size_t a, size_t b)
{
    Transition best { 0, {}, 1e100 };
    for (int turn = 0; turn < 4; ++turn) {
        const auto shift = corner(c, to, a) - rotate(corner(c, from, a), turn);
        const Vector2 offset(std::round(shift.x()), std::round(shift.y()));
        const auto errorA = corner(c, to, a) - (rotate(corner(c, from, a), turn) + offset);
        const auto errorB = corner(c, to, b) - (rotate(corner(c, from, b), turn) + offset);
        const double residual = std::max(errorA.length(), errorB.length());
        if (residual < best.residual)
            best = { turn, offset, residual };
    }
    return best;
}

std::map<Edge, std::vector<size_t>> incidentEdges(const Cover& c)
{
    std::map<Edge, std::vector<size_t>> edges;
    for (size_t f = 0; f < c.faces.size(); ++f)
        for (size_t i = 0; i < 4; ++i) {
            const auto e = std::minmax(c.faces[f][i], c.faces[f][(i + 1) % 4]);
            edges[{ e.first, e.second }].push_back(f);
        }
    return edges;
}

std::vector<std::pair<size_t, size_t>> star(const Cover& c, size_t center, size_t start)
{
    const auto edges = incidentEdges(c);
    std::vector<std::pair<size_t, size_t>> ring;
    size_t previous = c.faces.size(), current = start;
    do {
        bool found = false;
        for (const auto& [e, owners] : edges) {
            if ((e.first != center && e.second != center) || owners.size() != 2)
                continue;
            if (owners[0] != current && owners[1] != current)
                continue;
            const size_t next = owners[0] == current ? owners[1] : owners[0];
            if (next == previous)
                continue;
            ring.emplace_back(current, e.first == center ? e.second : e.first);
            previous = current;
            current = next;
            found = true;
            break;
        }
        require(found && ring.size() <= c.faces.size(), "star is not a closed fan");
    } while (current != start);
    return ring;
}

double sharedEdgeResidual(const Cover& c)
{
    double residual = 0;
    for (const auto& [e, owners] : incidentEdges(c)) {
        require(owners.size() <= 2, "nonmanifold cover");
        if (owners.size() == 2)
            residual = std::max(residual, transition(c, owners[0], owners[1], e.first, e.second).residual);
    }
    return residual;
}

std::pair<int, double> holonomy(const Cover& c, size_t center, size_t start, size_t valence)
{
    const auto ring = star(c, center, start);
    require(ring.size() == valence, "wrong closed star valence");
    const Vector2 initial = corner(c, start, center);
    Vector2 p = initial;
    int rotation = 0;
    for (size_t i = 0; i < ring.size(); ++i) {
        const auto [f, outer] = ring[i];
        const size_t next = ring[(i + 1) % ring.size()].first;
        const auto t = transition(c, f, next, center, outer);
        rotation = (rotation + t.turns) % 4;
        p = t.apply(p);
    }
    return { rotation, (p - initial).length() };
}

Cover disk()
{
    Cover c;
    c.vertices.resize(12);
    const std::array<size_t, 10> boundary { 2, 3, 6, 4, 5, 7, 8, 9, 10, 11 };
    for (size_t i = 0; i < boundary.size(); ++i) {
        const double angle = static_cast<double>(i) * 2.0 * std::numbers::pi / boundary.size();
        c.vertices[boundary[i]] = Vector3(std::cos(angle), std::sin(angle), 0.0);
    }
    const auto aOuter = c.vertices[3] + c.vertices[4];
    const auto bOuter = c.vertices[5] + c.vertices[8] + c.vertices[10] + c.vertices[2];
    c.vertices[0] = (5.0 * aOuter + bOuter) / 14.0;
    c.vertices[1] = (c.vertices[0] + bOuter) / 5.0;
    c.faces = { { 0, 1, 2, 3 }, { 1, 0, 4, 5 }, { 0, 3, 6, 4 },
        { 1, 5, 7, 8 }, { 1, 8, 9, 10 }, { 1, 10, 11, 2 } };
    c.uv.assign(c.faces.size(), UV { Vector2(0, 0), Vector2(2, 0), Vector2(2, 2), Vector2(0, 2) });
    return c;
}

Cover tube()
{
    Cover c;
    for (int z = 0; z < 5; ++z)
        for (int u = 0; u < 6; ++u) {
            const double angle = 2.0 * std::numbers::pi * u / 6.0;
            c.vertices.emplace_back(std::cos(angle), std::sin(angle), z);
        }
    for (size_t z = 0; z < 4; ++z)
        for (size_t u = 0; u < 6; ++u) {
            if ((u == 1 && z == 1) || (u == 4 && z == 2))
                continue;
            const size_t next = (u + 1) % 6;
            c.faces.push_back({ 6 * z + u, 6 * z + next, 6 * (z + 1) + next, 6 * (z + 1) + u });
            const double x = static_cast<double>(u), y = static_cast<double>(z);
            c.uv.push_back({ Vector2(x, y), Vector2(x + 1, y), Vector2(x + 1, y + 1), Vector2(x, y + 1) });
        }
    return c;
}

QExResult extract(const Cover& c)
{
    std::vector<std::vector<size_t>> triangles;
    std::vector<std::vector<Vector2>> uv;
    for (size_t f = 0; f < c.faces.size(); ++f)
        for (const auto indices : { std::array<size_t, 3> { 0, 1, 2 }, std::array<size_t, 3> { 0, 2, 3 } }) {
            triangles.push_back({ c.faces[f][indices[0]], c.faces[f][indices[1]], c.faces[f][indices[2]] });
            uv.push_back({ c.uv[f][indices[0]], c.uv[f][indices[1]], c.uv[f][indices[2]] });
        }
    QExResult result;
    require(AutoRemesher::extractQuadMeshQEx(c.vertices, triangles, uv, &result), "QEx extraction failed");
    require(result.validTriangles == triangles.size() && result.invalidTriangles == 0
            && result.invalidTransforms == 0 && result.unfoldedTriangles == 0,
        "exact cover was not accepted intact");
    return result;
}

std::vector<FaceKey> geometry(const QExResult& out)
{
    std::vector<FaceKey> keys;
    for (const auto& face : out.polygons) {
        require(face.size() == 4, "nonquad");
        FaceKey key;
        for (size_t i = 0; i < 4; ++i) {
            require(face[i] < out.vertices.size(), "bad output index");
            const auto& p = out.vertices[face[i]];
            require(std::isfinite(p.x()) && std::isfinite(p.y()) && std::isfinite(p.z()), "nonfinite output");
            key[i] = { std::llround(p.x() * 1e9), std::llround(p.y() * 1e9), std::llround(p.z() * 1e9) };
        }
        const auto first = std::min_element(key.begin(), key.end());
        std::rotate(key.begin(), first, key.end());
        require(std::set<Position>(key.begin(), key.end()).size() == 4, "degenerate quad");
        keys.push_back(key);
    }
    std::sort(keys.begin(), keys.end());
    require(std::adjacent_find(keys.begin(), keys.end()) == keys.end(), "duplicate quad");
    return keys;
}

std::pair<size_t, size_t> rims(const QExResult& result)
{
    std::map<Edge, size_t> edges;
    for (const auto& f : result.polygons)
        for (size_t i = 0; i < f.size(); ++i) {
            const auto e = std::minmax(f[i], f[(i + 1) % f.size()]);
            ++edges[{ e.first, e.second }];
        }
    std::map<size_t, std::vector<size_t>> adjacency;
    size_t total = 0;
    for (const auto& [e, n] : edges) {
        require(n <= 2, "nonmanifold output");
        if (n == 1) {
            ++total;
            adjacency[e.first].push_back(e.second);
            adjacency[e.second].push_back(e.first);
        }
    }
    std::set<size_t> visited;
    size_t loops = 0;
    for (const auto& [v, neighbors] : adjacency) {
        require(neighbors.size() == 2, "boundary branches");
        if (!visited.insert(v).second)
            continue;
        ++loops;
        std::vector<size_t> queue { v };
        while (!queue.empty()) {
            const size_t next = queue.back();
            queue.pop_back();
            for (const auto n : adjacency.at(next))
                if (visited.insert(n).second)
                    queue.push_back(n);
        }
    }
    return { loops, total };
}

Vector3 interpolate(const Cover& c, size_t face, double u, double v)
{
    const auto& f = c.faces[face];
    const auto& a = c.vertices[f[0]];
    const auto& b = c.vertices[f[1]];
    const auto& d = c.vertices[f[3]];
    const auto& e = c.vertices[f[2]];
    return u >= v ? a + u * (b - a) + v * (e - b) : a + v * (d - a) + u * (e - d);
}

void addExpectedQuad(QExResult& result, const std::array<Vector3, 4>& points)
{
    const size_t start = result.vertices.size();
    result.vertices.insert(result.vertices.end(), points.begin(), points.end());
    result.polygons.push_back({ start, start + 1, start + 2, start + 3 });
}

std::vector<FaceKey> diskGeometry(const Cover& c)
{
    QExResult result;
    for (size_t f = 0; f < c.faces.size(); ++f)
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) {
                const double u = i * 0.5, v = j * 0.5;
                addExpectedQuad(result, { interpolate(c, f, u, v), interpolate(c, f, u + 0.5, v), interpolate(c, f, u + 0.5, v + 0.5), interpolate(c, f, u, v + 0.5) });
            }
    return geometry(result);
}

std::vector<FaceKey> tubeGeometry(bool halfPhase)
{
    QExResult expected;
    const auto point = [](size_t u, double z) {
        const double angle = 2.0 * std::numbers::pi * (u % 6) / 6.0;
        return Vector3(std::cos(angle), std::sin(angle), z);
    };
    for (size_t u = 0; u < 6; ++u)
        for (int row = 0; row < (halfPhase ? 3 : 4); ++row) {
            const double y = static_cast<double>(row) + (halfPhase ? 0.5 : 0.0);
            const bool missesFirst = u == 1 && y < 2 && y + 1 > 1;
            const bool missesSecond = u == 4 && y < 3 && y + 1 > 2;
            if (missesFirst || missesSecond)
                continue;
            addExpectedQuad(expected, { point(u, y), point(u + 1, y), point(u + 1, y + 1), point(u, y + 1) });
        }
    return geometry(expected);
}

void exactTube(const Cover& c)
{
    require(sharedEdgeResidual(c) < 1e-12, "inexact tube transition");
    std::set<size_t> boundary;
    for (const auto& [edge, owners] : incidentEdges(c))
        if (owners.size() == 1) {
            boundary.insert(edge.first);
            boundary.insert(edge.second);
        }
    for (size_t vertex = 0; vertex < c.vertices.size(); ++vertex) {
        if (boundary.contains(vertex))
            continue;
        size_t start = 0;
        while (std::find(c.faces[start].begin(), c.faces[start].end(), vertex) == c.faces[start].end())
            ++start;
        const auto [turns, residual] = holonomy(c, vertex, start, 4);
        require(turns == 0 && residual < 1e-12, "invalid regular tube fixed point");
    }
}

void exactDisk(const Cover& c)
{
    require(sharedEdgeResidual(c) < 1e-12, "inexact chart transition");
    for (const auto [center, valence] : { std::pair<size_t, size_t> { 0, 3 }, { 1, 5 } }) {
        size_t start = 0;
        while (std::find(c.faces[start].begin(), c.faces[start].end(), center) == c.faces[start].end())
            ++start;
        const auto [turns, residual] = holonomy(c, center, start, valence);
        require((turns == 1 || turns == 3) && residual < 1e-12, "invalid singular star fixed point");
    }
}

void invalidDisk(Cover c)
{
    const auto ring = star(c, 1, 0);
    Cover invalid = c;
    Vector2 delta(0.005, 0.0);
    for (size_t i = 0; i < ring.size(); ++i) {
        const auto [f, outer] = ring[i];
        const auto it = std::find(c.faces[f].begin(), c.faces[f].end(), 1);
        auto& moved = invalid.uv[f][static_cast<size_t>(it - c.faces[f].begin())];
        moved = moved + delta;
        const auto t = transition(c, f, ring[(i + 1) % ring.size()].first, 1, outer);
        delta = rotate(delta, t.turns);
    }
    const double edgeError = sharedEdgeResidual(invalid);
    const auto [turn, starError] = holonomy(invalid, 1, 0, 5);
    require(edgeError > 0.001 && starError > 0.001 && turn != 0, "invalid replay was not rejected by exact preflight");
    std::cout << "invalid replay: edge residual " << edgeError << ", fixed-point residual " << starError << '\n';
}

} // namespace

int main()
{
    try {
        auto c = disk();
        exactDisk(c);
        auto baseline = extract(c);
        require(baseline.polygons.size() == 24 && baseline.vertices.size() == 35 && rims(baseline) == std::pair<size_t, size_t> { 1, 20 },
            "exact disk output topology mismatch");
        const auto shape = geometry(baseline);
        require(shape == diskGeometry(c), "disk differs from analytic cells");
        std::cout << "disk: 24 quads, 35 vertices, one 20-edge rim\n";
        invalidDisk(c);
        for (size_t f = 0; f < c.faces.size(); ++f)
            for (auto& p : c.uv[f])
                p = rotate(p, static_cast<int>(f % 4)) + Vector2(static_cast<double>(3 * f), -2.0 * f);
        exactDisk(c);
        const auto gauge = extract(c);
        require(geometry(gauge) == shape && gauge.vertices.size() == baseline.vertices.size() && rims(gauge) == rims(baseline), "integer chart gauge changed output");
        std::reverse(c.faces.begin(), c.faces.end());
        std::reverse(c.uv.begin(), c.uv.end());
        exactDisk(c);
        const auto reversed = extract(c);
        require(geometry(reversed) == shape && reversed.vertices.size() == baseline.vertices.size() && rims(reversed) == rims(baseline), "reverse chart order changed output");
        std::cout << "integer chart gauges and reverse face order: exact geometry and rim identity\n";
        auto t = tube();
        exactTube(t);
        const auto tubeBaseline = extract(t);
        require(geometry(tubeBaseline) == tubeGeometry(false), "tube differs from analytic cells");
        require(tubeBaseline.polygons.size() == 22 && tubeBaseline.vertices.size() == 30 && rims(tubeBaseline) == std::pair<size_t, size_t> { 4, 20 },
            "tube topology mismatch");
        std::cout << "tube: 22 quads, 30 vertices, four rims / 20 edges\n";
        for (auto& uv : t.uv)
            for (auto& p : uv)
                p = p + Vector2(0, 1);
        exactTube(t);
        const auto shifted = extract(t);
        require(geometry(shifted) == geometry(tubeBaseline) && shifted.vertices.size() == tubeBaseline.vertices.size()
                && rims(shifted) == rims(tubeBaseline),
            "integer tube phase changed output");
        for (auto& uv : t.uv)
            for (auto& p : uv)
                p = p + Vector2(0, 0.5);
        exactTube(t);
        const auto half = extract(t);
        std::cout << "tube half phase: " << half.polygons.size() << " quads, "
                  << half.dropNoExit << " no-exit, " << half.dropNoQEnd << " no-end\n";
        require(geometry(half) == tubeGeometry(true), "half phase did not respect clipped tube cells");
        std::cout << "tube integer and half-integer phases: analytic cells match\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
