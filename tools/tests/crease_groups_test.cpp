#include "../../src/cli/cli_crease_groups.h"
#include "../../src/cli/cli_uv_chart_groups.h"

#include <cstdio>

int main()
{
    using AutoRemesher::Vector3;
    const std::vector<Vector3> vertices {
        { 0, 0, 0 },
        { 1, 0, 0 },
        { 1, 1, 0 },
        { 0, 1, 0 },
        { 2, 0, 0 },
        { 2, 1, 0 },
        { 2, 0, 1 },
        { 2, 1, 1 },
        { 2, 0, -1 },
        { 2, 1, -1 },
    };
    const std::vector<std::vector<size_t>> folded {
        { 0, 1, 2, 3 },
        { 1, 4, 5, 2 },
        { 4, 6, 7, 5 },
    };
    if (cli::creaseFaceGroups(vertices, folded, 60.0) != std::vector<int> { 0, 0, 1 }
        || cli::creaseFaceGroups(vertices, folded, 120.0) != std::vector<int> { 0, 0, 0 }) {
        std::fprintf(stderr, "coplanar faces must join and a 90-degree fold must split at 60 degrees\n");
        return 1;
    }
    if (cli::creaseFaceGroups(vertices, folded, 0.0) != std::vector<int> { 0, 1, 2 }) {
        std::fprintf(stderr, "zero crease angle must split even coplanar faces\n");
        return 1;
    }
    auto nonManifold = folded;
    nonManifold.push_back({ 4, 8, 9, 5 });
    if (cli::creaseFaceGroups(vertices, nonManifold, 120.0) != std::vector<int> { 0, 0, 1, 2 }) {
        std::fprintf(stderr, "non-manifold edges must not join groups\n");
        return 1;
    }
    using AutoRemesher::Vector2;
    const std::vector<std::vector<size_t>> topology { { 0, 1, 2 }, { 1, 0, 3 }, { 4, 5, 6 } };
    std::vector<std::vector<Vector2>> uv {
        { { 0, 0 }, { 1, 0 }, { 0, 1 } },
        { { 1, 0 }, { 0, 0 }, { 0, -1 } },
        { { 0, 0 }, { 1, 0 }, { 0, 1 } },
    };
    if (cli::uvChartFaceGroups(topology, uv) != std::vector<int> { 0, 0, 1 }) {
        std::fprintf(stderr, "coincident but disconnected faces must not join a UV chart\n");
        return 1;
    }
    std::swap(uv[1][0], uv[1][1]);
    if (cli::uvChartFaceGroups(topology, uv) != std::vector<int> { 0, 1, 2 }) {
        std::fprintf(stderr, "inverting UV positions across the same geometric edge must remain a seam\n");
        return 1;
    }
    std::swap(uv[1][0], uv[1][1]);
    const auto sameTile = uv[1];
    for (auto& point : uv[1])
        point = point + Vector2 { 1, 0 };
    if (cli::uvChartFaceGroups(topology, uv) != std::vector<int> { 0, 1, 2 }) {
        std::fprintf(stderr, "an integer U tile shift must not wrap across the edge\n");
        return 1;
    }
    uv[1] = sameTile;
    auto nonManifoldTopology = topology;
    nonManifoldTopology.push_back({ 0, 1, 7 });
    uv.push_back({ { 0, 0 }, { 1, 0 }, { 0, -2 } });
    if (cli::uvChartFaceGroups(nonManifoldTopology, uv) != std::vector<int> { 0, 1, 2, 3 }) {
        std::fprintf(stderr, "UVs on a non-manifold edge must not join charts\n");
        return 1;
    }
    uv.back()[2] = { 2, 0 };
    if (cli::uvChartFaceGroups(nonManifoldTopology, uv)) {
        std::fprintf(stderr, "degenerate output UVs are unsupported, not an invented chart\n");
        return 1;
    }
    return 0;
}
