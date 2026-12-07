/*
 * AutoRemesher headless CLI - the barycentric attribute migration of a remesh.
 *
 * A remeshed mesh has new vertices at new positions; every per-vertex channel the
 * source document carried has to be re-derived for them.  One source of truth
 * does that: SkinTransfer's VertexSourceHit (the closest accepted source triangle
 * and the barycentric weights inside it), so COLOR_0, the morph target deltas, the
 * second UV channel and the "_"-prefixed custom attributes are all the same
 * weighted sum over three source vertices.  Computing a second nearest-triangle
 * map for the UV channel alone would be a second answer to one question, and the
 * two answers disagree at every seam.
 *
 * The stage lives in its own translation unit because cli_gltf_export.cpp is at
 * the size budget and this block grows with every attribute glTF gains.
 */
#ifndef AUTO_REMESHER_CLI_GLTF_ATTRIBUTES_H
#define AUTO_REMESHER_CLI_GLTF_ATTRIBUTES_H

#include "cli_gltf_scene.h"

#include <array>
#include <cstddef>
#include <vector>

namespace cli {

// Every channel one run re-derives from the source document.  An empty block
// means "the source did not carry it", which is what keeps the writer from
// emitting an accessor for data the file never had.
struct GltfTransferredAttributes {
    std::vector<std::array<float, 4>> vertexColors;
    size_t vertexColorComponents = 0;
    std::vector<GltfMorphTarget> morphTargets;
    std::vector<std::array<float, 2>> vertexUvs1;
    std::vector<GltfCustomAttribute> customAttributes;
};

// Transfer COLOR_0, primitive.targets[] (POSITION/NORMAL/TANGENT deltas),
// TEXCOORD_1 and the "_" custom attributes onto the remeshed mesh.
//
// existingHits is the skin transfer's hit list when the run did one; a mesh that
// carried no skin computes its own map here, so a static asset and a rigged one
// migrate the same way.  transferTexcoord1 is the --no-transfer-texcoord1 switch:
// with it off the second UV channel stays behind and nothing else changes.
void transferGltfVertexAttributes(const GltfScene& scene,
    const std::vector<AutoRemesher::Vector3>& remeshedVertices,
    const std::vector<AutoRemesher::Vector3>& remeshedNormals,
    const std::vector<std::vector<size_t>>& remeshedFaces,
    const std::vector<int>* remeshedFaceMaterials,
    const std::vector<AutoRemesher::VertexSourceHit>* existingHits,
    bool transferTexcoord1,
    GltfTransferredAttributes* out);

} // namespace cli

#endif
