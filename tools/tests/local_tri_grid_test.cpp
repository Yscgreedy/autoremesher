#include <core/extract/quadextractor_quadopt_internal.h>

#include <array>
#include <cstddef>
#include <iostream>
#include <vector>

int main()
{
    using AutoRemesher::detail::LocalTriGrid;
    std::vector<AutoRemesher::Vector3> vertices {
        { 0, 0, 0 }, { 2, 0, 0 }, { 2, 2, 0 }, { 0, 2, 0 },
        { 0.75, 0.5, -1 }, { 0.75, 0.5, 1 }, { 1.25, 0.5, 0.2 }
    };
    std::vector<std::vector<size_t>> faces { { 0, 1, 2, 3 }, { 4, 5, 6 } };
    constexpr std::array<size_t, 1> quad { 0 };
    constexpr std::array<size_t, 1> triangle { 1 };
    LocalTriGrid grid;
    grid.build(vertices, faces, 0.5);
    for (size_t step = 0; step < 4096; ++step) {
        const bool crossing = 0 == step % 2;
        if (grid.countFaceSetSelfIntersections(quad) != crossing
            || grid.countFaceSetSelfIntersections(triangle) != crossing) {
            std::cerr << "Stale intersection after moving between cells at step " << step << '\n';
            return 1;
        }
        grid.removeFace(1);
        if (grid.countFaceSetSelfIntersections(quad) != 0) {
            std::cerr << "Removed triangle still intersects the quad\n";
            return 1;
        }
        for (const size_t v : faces[1])
            vertices[v] += AutoRemesher::Vector3(crossing ? 4.0 : -4.0, 0, 0);
        grid.removeFace(0);
        grid.insertFace(1);
        grid.insertFace(0);
        if (grid.slotCount() != 3) {
            std::cerr << "Reinsertion retained more than three triangle slots\n";
            return 1;
        }
    }

    for (size_t attempt = 0; attempt < 32; ++attempt) {
        faces.push_back({ 0, 1, 2, 3 });
        grid.insertFace(2);
        if (grid.slotCount() != 5 || grid.countFaceSetSelfIntersections(triangle) != 1) {
            std::cerr << "Temporary quad did not reuse the previous trial's slots\n";
            return 1;
        }
        grid.removeFace(2);
        faces.pop_back();
    }
    grid.build(vertices, faces, 0.5);
    if (grid.slotCount() != 3 || grid.countFaceSetSelfIntersections(quad) != 1) {
        std::cerr << "Rebuilt grid kept retired slots from previous trials\n";
        return 1;
    }
    return 0;
}
