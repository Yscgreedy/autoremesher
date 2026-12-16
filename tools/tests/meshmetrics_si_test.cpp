#include <AutoRemesher/MeshMetrics>
#include <array>
#include <iostream>
#include <vector>

int main()
{
    using AutoRemesher::Vector3;
    struct CoplanarCase {
        double offset;
        size_t overlaps;
        size_t contacts;
    };
    const std::array<CoplanarCase, 3> cases { {
        { 1.99, 1, 0 },
        { 2.00, 0, 1 },
        { 2.01, 0, 0 },
    } };
    const std::vector<std::vector<size_t>> faces { { 0, 1, 2 }, { 3, 4, 5 } };
    for (const double scale : { 1e-4, 1.0, 1e3 }) {
        for (const auto& test : cases) {
            std::vector<Vector3> vertices {
                { 0, 0, 0 },
                { 2, 0, 0 },
                { 0, 2, 0 },
                { test.offset, 0, 0 },
                { test.offset + 2, 0, 0 },
                { test.offset, 2, 0 },
            };
            for (auto& vertex : vertices)
                vertex *= scale;
            const auto morph = AutoRemesher::collectMorph(vertices, faces, 0);
            if (morph.siCoplanarOverlapFacePairCount != test.overlaps
                || morph.siContactFacePairCount != test.contacts
                || morph.siPenetratingFacePairCount != 0
                || morph.haveSiPenetrationDepth
                || morph.selfIntersectingFaces != 0) {
                std::cerr << "Wrong coplanar classification at scale " << scale
                          << ", offset " << test.offset << ": overlap "
                          << morph.siCoplanarOverlapFacePairCount << ", contact "
                          << morph.siContactFacePairCount << '\n';
                return 1;
            }
        }
    }
    return 0;
}
