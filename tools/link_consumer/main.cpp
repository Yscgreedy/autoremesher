// Out-of-tree link probe: the only include root is the installed package, and
// the only library is the exported AutoRemesher::core.  Pulling the pipeline
// object forces cover/param/extract/field/numeric/third-party and TBB to resolve.
#include <AutoRemesher/AutoRemesher>

#include <cstdio>
#include <vector>

using AutoRemesher::Vector3;

int main()
{
    const std::vector<Vector3> vertices = {
        Vector3(-1.0, -1.0, -1.0),
        Vector3(1.0, -1.0, -1.0),
        Vector3(1.0, 1.0, -1.0),
        Vector3(-1.0, 1.0, -1.0),
        Vector3(-1.0, -1.0, 1.0),
        Vector3(1.0, -1.0, 1.0),
        Vector3(1.0, 1.0, 1.0),
        Vector3(-1.0, 1.0, 1.0),
    };
    const std::vector<std::vector<size_t>> triangles = {
        { 0, 2, 1 },
        { 0, 3, 2 },
        { 4, 5, 6 },
        { 4, 6, 7 },
        { 0, 1, 5 },
        { 0, 5, 4 },
        { 1, 2, 6 },
        { 1, 6, 5 },
        { 2, 3, 7 },
        { 2, 7, 6 },
        { 3, 0, 4 },
        { 3, 4, 7 },
    };

    AutoRemesher::AutoRemesher remesher(vertices, triangles);
    // #165: the grouped-settings entry.  A caller that wants two knobs should not
    // have to spell two calls, and a caller that wants none should not have to
    // restate the defaults - so this probe goes through configure() with everything
    // but the budget left at its default, which must produce exactly what
    // setTargetTriangleCount(400) alone used to produce.  Every field in the struct
    // starts at the value the corresponding setter's absence gives, so a partly
    // filled group is the same run an untouched remesher would have had.
    // The single-knob setters stay covered by the CLI, which calls all of them.
    AutoRemesher::RemeshSettings settings;
    settings.remesh.targetTriangleCount = 400;
    remesher.configure(settings);
    if (!remesher.remesh()) {
        std::fprintf(stderr, "remesh failed\n");
        return 1;
    }
    std::printf("quads=%zu vertices=%zu\n",
        remesher.remeshedQuads().size(), remesher.remeshedVertices().size());
    return remesher.remeshedQuads().empty() ? 2 : 0;
}
